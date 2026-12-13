#pragma once

#include "redis/types.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mini_redis {

// Dual-indexed Sorted Set: O(1) score lookup via transparent StringMap + O(log N) range queries via std::set.
struct ZSetData {
    StringMap<double> member_to_score;
    std::set<std::pair<double, std::string>> ordered;

    // Inserts or updates a member's score. Returns true if newly inserted, false if updated.
    bool upsert(std::string_view member, double score) {
        if (const auto it = member_to_score.find(member); it != member_to_score.end()) {
            ordered.erase({it->second, it->first});
            it->second = score;
            ordered.emplace(score, it->first);
            return false;
        }
        std::string owned{member};
        ordered.emplace(score, owned);
        member_to_score.emplace(std::move(owned), score);
        return true;
    }

    bool erase(std::string_view member) {
        const auto it = member_to_score.find(member);
        if (it == member_to_score.end()) {
            return false;
        }
        ordered.erase({it->second, it->first});
        member_to_score.erase(it);
        return true;
    }

    [[nodiscard]] bool empty() const noexcept { return member_to_score.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return member_to_score.size(); }
};

struct LoadedSnapshot {
    StringMap<std::string> strings;
    StringMap<std::deque<std::string>> lists;
    StringMap<StringMap<std::string>> hashes;
    StringMap<StringSet> sets;
    StringMap<ZSetData> zsets;
    StringMap<EpochMs> expirations;
};

// Abstract persistence backend interface (pure in-memory mode vs. SQLite3 WAL).
class IStorage {
public:
    virtual ~IStorage() = default;

    virtual void load_all(LoadedSnapshot& out) = 0;

    virtual void save_string(std::string_view key, std::string_view value,
                             std::optional<EpochMs> expire_at) = 0;
    virtual void save_list(std::string_view key, const std::deque<std::string>& items,
                           std::optional<EpochMs> expire_at) = 0;
    virtual void save_hash_fields(std::string_view key,
                                  std::span<const std::pair<std::string_view, std::string_view>> fields,
                                  std::optional<EpochMs> expire_at) = 0;
    virtual void delete_hash_fields(std::string_view key,
                                    std::span<const std::string_view> fields) = 0;
    virtual void save_set_members(std::string_view key,
                                  std::span<const std::string_view> members,
                                  std::optional<EpochMs> expire_at) = 0;
    virtual void delete_set_members(std::string_view key,
                                    std::span<const std::string_view> members) = 0;
    virtual void save_zset_members(std::string_view key,
                                   std::span<const std::pair<std::string_view, double>> members,
                                   std::optional<EpochMs> expire_at) = 0;
    virtual void delete_zset_members(std::string_view key,
                                     std::span<const std::string_view> members) = 0;

    virtual void set_expiration(std::string_view key, std::optional<EpochMs> expire_at) = 0;
    virtual void delete_key(std::string_view key) = 0;
    virtual void flush_all() = 0;
};

// Embedded SQLite3 storage backend with WAL mode, ACID transactions,
// RAII smart handles, binary-safe BLOB storage, and cached prepared statements (Pimpl).
class SqliteStorage final : public IStorage {
public:
    explicit SqliteStorage(std::string_view db_path);
    ~SqliteStorage() override;

    SqliteStorage(const SqliteStorage&) = delete;
    SqliteStorage& operator=(const SqliteStorage&) = delete;
    SqliteStorage(SqliteStorage&&) noexcept;
    SqliteStorage& operator=(SqliteStorage&&) noexcept;

    void load_all(LoadedSnapshot& out) override;

    void save_string(std::string_view key, std::string_view value,
                     std::optional<EpochMs> expire_at) override;
    void save_list(std::string_view key, const std::deque<std::string>& items,
                   std::optional<EpochMs> expire_at) override;
    void save_hash_fields(std::string_view key,
                          std::span<const std::pair<std::string_view, std::string_view>> fields,
                          std::optional<EpochMs> expire_at) override;
    void delete_hash_fields(std::string_view key,
                            std::span<const std::string_view> fields) override;
    void save_set_members(std::string_view key,
                          std::span<const std::string_view> members,
                          std::optional<EpochMs> expire_at) override;
    void delete_set_members(std::string_view key,
                            std::span<const std::string_view> members) override;
    void save_zset_members(std::string_view key,
                           std::span<const std::pair<std::string_view, double>> members,
                           std::optional<EpochMs> expire_at) override;
    void delete_zset_members(std::string_view key,
                             std::span<const std::string_view> members) override;

    void set_expiration(std::string_view key, std::optional<EpochMs> expire_at) override;
    void delete_key(std::string_view key) override;
    void flush_all() override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mini_redis
