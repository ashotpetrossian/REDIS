#include "redis/storage.hpp"

#include <sqlite3.h>

#include <array>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mini_redis {

namespace {

struct SqliteDbDeleter {
    void operator()(sqlite3* db) const noexcept {
        if (db != nullptr) {
            sqlite3_close(db);
        }
    }
};

struct SqliteStmtDeleter {
    void operator()(sqlite3_stmt* stmt) const noexcept {
        if (stmt != nullptr) {
            sqlite3_finalize(stmt);
        }
    }
};

using UniqueDb = std::unique_ptr<sqlite3, SqliteDbDeleter>;
using UniqueStmt = std::unique_ptr<sqlite3_stmt, SqliteStmtDeleter>;

class StmtResetGuard {
public:
    explicit StmtResetGuard(sqlite3_stmt* stmt) noexcept : stmt_(stmt) {}
    ~StmtResetGuard() {
        if (stmt_ != nullptr) {
            sqlite3_reset(stmt_);
            sqlite3_clear_bindings(stmt_);
        }
    }
    StmtResetGuard(const StmtResetGuard&) = delete;
    StmtResetGuard& operator=(const StmtResetGuard&) = delete;

private:
    sqlite3_stmt* stmt_;
};

class TxGuard {
public:
    explicit TxGuard(sqlite3* db) : db_(db) { exec("BEGIN IMMEDIATE;"); }
    ~TxGuard() {
        if (!committed_) {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
    }
    TxGuard(const TxGuard&) = delete;
    TxGuard& operator=(const TxGuard&) = delete;

    void commit() {
        exec("COMMIT;");
        committed_ = true;
    }

private:
    sqlite3* db_;
    bool committed_ = false;

    void exec(const char* sql) {
        char* err = nullptr;
        if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
            std::string msg = err ? err : "unknown error";
            sqlite3_free(err);
            throw std::runtime_error("SQLite transaction error: " + msg);
        }
    }
};

void bind_blob(sqlite3_stmt* stmt, int idx, std::string_view data) {
    // Pass non-null dummy pointer for empty blobs so SQLite stores empty BLOB ("") rather than NULL.
    static constexpr char kEmpty = '\0';
    const void* ptr = data.empty() ? static_cast<const void*>(&kEmpty) : static_cast<const void*>(data.data());
    if (sqlite3_bind_blob(stmt, idx, ptr, static_cast<int>(data.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error("SQLite bind_blob failed");
    }
}

void bind_text(sqlite3_stmt* stmt, int idx, std::string_view data) {
    static constexpr char kEmpty = '\0';
    const char* ptr = data.empty() ? &kEmpty : data.data();
    if (sqlite3_bind_text(stmt, idx, ptr, static_cast<int>(data.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error("SQLite bind_text failed");
    }
}

void bind_int64(sqlite3_stmt* stmt, int idx, std::int64_t val) {
    if (sqlite3_bind_int64(stmt, idx, val) != SQLITE_OK) {
        throw std::runtime_error("SQLite bind_int64 failed");
    }
}

void bind_double(sqlite3_stmt* stmt, int idx, double val) {
    if (sqlite3_bind_double(stmt, idx, val) != SQLITE_OK) {
        throw std::runtime_error("SQLite bind_double failed");
    }
}

void bind_null(sqlite3_stmt* stmt, int idx) {
    if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) {
        throw std::runtime_error("SQLite bind_null failed");
    }
}

void step_done(sqlite3* db, sqlite3_stmt* stmt) {
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw std::runtime_error(std::string("SQLite step failed: ") + sqlite3_errmsg(db));
    }
}

[[nodiscard]] std::string col_bytes(sqlite3_stmt* stmt, int col) {
    const void* ptr = sqlite3_column_blob(stmt, col);
    const int bytes = sqlite3_column_bytes(stmt, col);
    if (ptr == nullptr || bytes <= 0) {
        return {};
    }
    return std::string(static_cast<const char*>(ptr), static_cast<std::size_t>(bytes));
}

} // namespace

struct SqliteStorage::Impl {
    UniqueDb db;

    // Cached prepared statements eliminate per-operation SQL compilation overhead.
    UniqueStmt upsert_meta_stmt;
    UniqueStmt set_expiration_stmt;
    UniqueStmt insert_string_stmt;
    UniqueStmt insert_list_stmt;
    UniqueStmt insert_hash_stmt;
    UniqueStmt delete_hash_stmt;
    UniqueStmt insert_set_stmt;
    UniqueStmt delete_set_stmt;
    UniqueStmt insert_zset_stmt;
    UniqueStmt delete_zset_stmt;
    std::array<UniqueStmt, 6> delete_key_stmts;

    explicit Impl(std::string_view db_path) {
        std::string owned_path{db_path};
        sqlite3* raw_db = nullptr;
        constexpr int kFlags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
        if (sqlite3_open_v2(owned_path.c_str(), &raw_db, kFlags, nullptr) != SQLITE_OK) {
            std::string msg = raw_db ? sqlite3_errmsg(raw_db) : "unable to allocate sqlite3 handle";
            if (raw_db != nullptr) {
                sqlite3_close(raw_db);
            }
            throw std::runtime_error("Failed to open SQLite database '" + owned_path + "': " + msg);
        }
        db.reset(raw_db);

        sqlite3_busy_timeout(db.get(), 5000);
        exec_sql("PRAGMA journal_mode=WAL;");
        exec_sql("PRAGMA synchronous=NORMAL;");
        exec_sql("PRAGMA temp_store=MEMORY;");
        exec_sql("PRAGMA foreign_keys=ON;");

        init_schema();
        prepare_statements();
    }

    void exec_sql(const char* sql) {
        char* err = nullptr;
        if (sqlite3_exec(db.get(), sql, nullptr, nullptr, &err) != SQLITE_OK) {
            std::string msg = err ? err : "unknown SQLite error";
            sqlite3_free(err);
            throw std::runtime_error("SQLite exec error: " + msg);
        }
    }

    [[nodiscard]] UniqueStmt prepare(const char* sql) {
        sqlite3_stmt* raw_stmt = nullptr;
        if (sqlite3_prepare_v2(db.get(), sql, -1, &raw_stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(std::string("SQLite prepare failed: ") + sqlite3_errmsg(db.get()));
        }
        return UniqueStmt{raw_stmt};
    }

    void init_schema() {
        exec_sql(R"SQL(
            CREATE TABLE IF NOT EXISTS kv_meta (
                key          BLOB PRIMARY KEY,
                type         TEXT NOT NULL,
                expire_at_ms INTEGER
            );
            CREATE TABLE IF NOT EXISTS kv_strings (
                key   BLOB PRIMARY KEY,
                value BLOB NOT NULL
            );
            CREATE TABLE IF NOT EXISTS kv_lists (
                key   BLOB NOT NULL,
                idx   INTEGER NOT NULL,
                value BLOB NOT NULL,
                PRIMARY KEY (key, idx)
            );
            CREATE TABLE IF NOT EXISTS kv_hashes (
                key   BLOB NOT NULL,
                field BLOB NOT NULL,
                value BLOB NOT NULL,
                PRIMARY KEY (key, field)
            );
            CREATE TABLE IF NOT EXISTS kv_sets (
                key    BLOB NOT NULL,
                member BLOB NOT NULL,
                PRIMARY KEY (key, member)
            );
            CREATE TABLE IF NOT EXISTS kv_zsets (
                key    BLOB NOT NULL,
                member BLOB NOT NULL,
                score  REAL NOT NULL,
                PRIMARY KEY (key, member)
            );
        )SQL");
    }

    void prepare_statements() {
        upsert_meta_stmt    = prepare("INSERT OR REPLACE INTO kv_meta (key, type, expire_at_ms) VALUES (?, ?, ?);");
        set_expiration_stmt = prepare("UPDATE kv_meta SET expire_at_ms = ? WHERE key = ?;");
        insert_string_stmt  = prepare("INSERT OR REPLACE INTO kv_strings (key, value) VALUES (?, ?);");
        insert_list_stmt    = prepare("INSERT INTO kv_lists (key, idx, value) VALUES (?, ?, ?);");
        insert_hash_stmt    = prepare("INSERT OR REPLACE INTO kv_hashes (key, field, value) VALUES (?, ?, ?);");
        delete_hash_stmt    = prepare("DELETE FROM kv_hashes WHERE key = ? AND field = ?;");
        insert_set_stmt     = prepare("INSERT OR IGNORE INTO kv_sets (key, member) VALUES (?, ?);");
        delete_set_stmt     = prepare("DELETE FROM kv_sets WHERE key = ? AND member = ?;");
        insert_zset_stmt    = prepare("INSERT OR REPLACE INTO kv_zsets (key, member, score) VALUES (?, ?, ?);");
        delete_zset_stmt    = prepare("DELETE FROM kv_zsets WHERE key = ? AND member = ?;");

        static constexpr std::array<const char*, 6> kDeleteSql = {
            "DELETE FROM kv_strings WHERE key = ?;",
            "DELETE FROM kv_lists   WHERE key = ?;",
            "DELETE FROM kv_hashes  WHERE key = ?;",
            "DELETE FROM kv_sets    WHERE key = ?;",
            "DELETE FROM kv_zsets   WHERE key = ?;",
            "DELETE FROM kv_meta    WHERE key = ?;"
        };
        for (std::size_t i = 0; i < kDeleteSql.size(); ++i) {
            delete_key_stmts[i] = prepare(kDeleteSql[i]);
        }
    }

    void upsert_meta(std::string_view key, ValueType type, std::optional<EpochMs> expire_at) {
        sqlite3_stmt* st = upsert_meta_stmt.get();
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_text(st, 2, value_type_to_string(type));
        if (expire_at) {
            bind_int64(st, 3, expire_at->count());
        } else {
            bind_null(st, 3);
        }
        step_done(db.get(), st);
    }

    void delete_key_internal(std::string_view key) {
        for (const auto& stmt : delete_key_stmts) {
            sqlite3_stmt* st = stmt.get();
            StmtResetGuard guard(st);
            bind_blob(st, 1, key);
            step_done(db.get(), st);
        }
    }
};

SqliteStorage::SqliteStorage(std::string_view db_path)
    : impl_(std::make_unique<Impl>(db_path)) {}

SqliteStorage::~SqliteStorage() = default;
SqliteStorage::SqliteStorage(SqliteStorage&&) noexcept = default;
SqliteStorage& SqliteStorage::operator=(SqliteStorage&&) noexcept = default;

void SqliteStorage::load_all(LoadedSnapshot& out) {
    {
        auto st = impl_->prepare("SELECT key, expire_at_ms FROM kv_meta WHERE expire_at_ms IS NOT NULL;");
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            out.expirations.emplace(col_bytes(st.get(), 0), EpochMs{sqlite3_column_int64(st.get(), 1)});
        }
    }
    {
        auto st = impl_->prepare("SELECT key, value FROM kv_strings;");
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            out.strings.insert_or_assign(col_bytes(st.get(), 0), col_bytes(st.get(), 1));
        }
    }
    {
        auto st = impl_->prepare("SELECT key, value FROM kv_lists ORDER BY key, idx ASC;");
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            out.lists[col_bytes(st.get(), 0)].push_back(col_bytes(st.get(), 1));
        }
    }
    {
        auto st = impl_->prepare("SELECT key, field, value FROM kv_hashes;");
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            out.hashes[col_bytes(st.get(), 0)].insert_or_assign(col_bytes(st.get(), 1), col_bytes(st.get(), 2));
        }
    }
    {
        auto st = impl_->prepare("SELECT key, member FROM kv_sets;");
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            out.sets[col_bytes(st.get(), 0)].insert(col_bytes(st.get(), 1));
        }
    }
    {
        auto st = impl_->prepare("SELECT key, member, score FROM kv_zsets;");
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            out.zsets[col_bytes(st.get(), 0)].upsert(col_bytes(st.get(), 1), sqlite3_column_double(st.get(), 2));
        }
    }
}

void SqliteStorage::save_string(std::string_view key, std::string_view value,
                                std::optional<EpochMs> expire_at) {
    TxGuard tx(impl_->db.get());
    impl_->delete_key_internal(key);
    impl_->upsert_meta(key, ValueType::String, expire_at);
    {
        sqlite3_stmt* st = impl_->insert_string_stmt.get();
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_blob(st, 2, value);
        step_done(impl_->db.get(), st);
    }
    tx.commit();
}

void SqliteStorage::save_list(std::string_view key, const std::deque<std::string>& items,
                              std::optional<EpochMs> expire_at) {
    TxGuard tx(impl_->db.get());
    impl_->delete_key_internal(key);
    if (!items.empty()) {
        impl_->upsert_meta(key, ValueType::List, expire_at);
        sqlite3_stmt* st = impl_->insert_list_stmt.get();
        for (std::size_t i = 0; i < items.size(); ++i) {
            StmtResetGuard guard(st);
            bind_blob(st, 1, key);
            bind_int64(st, 2, static_cast<std::int64_t>(i));
            bind_blob(st, 3, items[i]);
            step_done(impl_->db.get(), st);
        }
    }
    tx.commit();
}

void SqliteStorage::save_hash_fields(std::string_view key,
                                     std::span<const std::pair<std::string_view, std::string_view>> fields,
                                     std::optional<EpochMs> expire_at) {
    TxGuard tx(impl_->db.get());
    impl_->upsert_meta(key, ValueType::Hash, expire_at);
    sqlite3_stmt* st = impl_->insert_hash_stmt.get();
    for (const auto& [field, val] : fields) {
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_blob(st, 2, field);
        bind_blob(st, 3, val);
        step_done(impl_->db.get(), st);
    }
    tx.commit();
}

void SqliteStorage::delete_hash_fields(std::string_view key,
                                       std::span<const std::string_view> fields) {
    TxGuard tx(impl_->db.get());
    sqlite3_stmt* st = impl_->delete_hash_stmt.get();
    for (const std::string_view field : fields) {
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_blob(st, 2, field);
        step_done(impl_->db.get(), st);
    }
    tx.commit();
}

void SqliteStorage::save_set_members(std::string_view key,
                                     std::span<const std::string_view> members,
                                     std::optional<EpochMs> expire_at) {
    TxGuard tx(impl_->db.get());
    impl_->upsert_meta(key, ValueType::Set, expire_at);
    sqlite3_stmt* st = impl_->insert_set_stmt.get();
    for (const std::string_view m : members) {
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_blob(st, 2, m);
        step_done(impl_->db.get(), st);
    }
    tx.commit();
}

void SqliteStorage::delete_set_members(std::string_view key,
                                       std::span<const std::string_view> members) {
    TxGuard tx(impl_->db.get());
    sqlite3_stmt* st = impl_->delete_set_stmt.get();
    for (const std::string_view m : members) {
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_blob(st, 2, m);
        step_done(impl_->db.get(), st);
    }
    tx.commit();
}

void SqliteStorage::save_zset_members(std::string_view key,
                                      std::span<const std::pair<std::string_view, double>> members,
                                      std::optional<EpochMs> expire_at) {
    TxGuard tx(impl_->db.get());
    impl_->upsert_meta(key, ValueType::ZSet, expire_at);
    sqlite3_stmt* st = impl_->insert_zset_stmt.get();
    for (const auto& [m, score] : members) {
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_blob(st, 2, m);
        bind_double(st, 3, score);
        step_done(impl_->db.get(), st);
    }
    tx.commit();
}

void SqliteStorage::delete_zset_members(std::string_view key,
                                        std::span<const std::string_view> members) {
    TxGuard tx(impl_->db.get());
    sqlite3_stmt* st = impl_->delete_zset_stmt.get();
    for (const std::string_view m : members) {
        StmtResetGuard guard(st);
        bind_blob(st, 1, key);
        bind_blob(st, 2, m);
        step_done(impl_->db.get(), st);
    }
    tx.commit();
}

void SqliteStorage::set_expiration(std::string_view key, std::optional<EpochMs> expire_at) {
    sqlite3_stmt* st = impl_->set_expiration_stmt.get();
    StmtResetGuard guard(st);
    if (expire_at) {
        bind_int64(st, 1, expire_at->count());
    } else {
        bind_null(st, 1);
    }
    bind_blob(st, 2, key);
    step_done(impl_->db.get(), st);
}

void SqliteStorage::delete_key(std::string_view key) {
    TxGuard tx(impl_->db.get());
    impl_->delete_key_internal(key);
    tx.commit();
}

void SqliteStorage::flush_all() {
    TxGuard tx(impl_->db.get());
    impl_->exec_sql("DELETE FROM kv_strings;");
    impl_->exec_sql("DELETE FROM kv_lists;");
    impl_->exec_sql("DELETE FROM kv_hashes;");
    impl_->exec_sql("DELETE FROM kv_sets;");
    impl_->exec_sql("DELETE FROM kv_zsets;");
    impl_->exec_sql("DELETE FROM kv_meta;");
    tx.commit();
}

} // namespace mini_redis
