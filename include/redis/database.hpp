#pragma once

#include "redis/resp.hpp"
#include "redis/storage.hpp"
#include "redis/types.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace mini_redis {

struct SetOptions {
    std::optional<std::chrono::milliseconds> ttl;
    bool nx = false; // only set if key does not exist
    bool xx = false; // only set if key already exists
};

// Thread-safe C++20 in-memory Redis engine backed by transparent STL containers,
// cooperative std::jthread active TTL reaper, and optional SQLite3 WAL persistence.
class Database {
public:
    using SetOptions = mini_redis::SetOptions;

    explicit Database(std::unique_ptr<IStorage> storage = nullptr);
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    // General & Key Management
    [[nodiscard]] std::vector<std::string> keys(std::string_view pattern = "*");
    [[nodiscard]] std::int64_t del(std::span<const std::string> keys_to_del);
    [[nodiscard]] std::int64_t exists(std::span<const std::string> keys_to_check) const;
    [[nodiscard]] std::string_view type(std::string_view key) const;
    [[nodiscard]] std::int64_t dbsize() const;
    void flushall();
    [[nodiscard]] bool expire(std::string_view key, std::chrono::seconds ttl);
    [[nodiscard]] bool pexpire(std::string_view key, std::chrono::milliseconds ttl);
    [[nodiscard]] std::int64_t ttl(std::string_view key) const;   // -2 missing, -1 no TTL, >=0 sec
    [[nodiscard]] std::int64_t pttl(std::string_view key) const;  // -2 missing, -1 no TTL, >=0 ms
    [[nodiscard]] bool persist(std::string_view key);

    // String Commands
    [[nodiscard]] bool set(std::string_view key, std::string_view value, const SetOptions& opts = {});
    [[nodiscard]] RespValue get(std::string_view key) const;
    [[nodiscard]] RespValue getrange(std::string_view key, std::int64_t start, std::int64_t end) const;
    [[nodiscard]] RespValue incrby(std::string_view key, std::int64_t delta);
    [[nodiscard]] RespValue append(std::string_view key, std::string_view suffix);
    [[nodiscard]] RespValue strlen(std::string_view key) const;
    void mset(std::span<const std::pair<std::string_view, std::string_view>> pairs);
    [[nodiscard]] RespValue mget(std::span<const std::string> keys_to_get) const;

    // List Commands
    [[nodiscard]] RespValue lpush(std::string_view key, std::span<const std::string> values, bool only_if_exists = false);
    [[nodiscard]] RespValue rpush(std::string_view key, std::span<const std::string> values, bool only_if_exists = false);
    [[nodiscard]] RespValue lpop(std::string_view key, std::optional<std::int64_t> count = std::nullopt);
    [[nodiscard]] RespValue rpop(std::string_view key, std::optional<std::int64_t> count = std::nullopt);
    [[nodiscard]] RespValue lrange(std::string_view key, std::int64_t start, std::int64_t stop) const;
    [[nodiscard]] RespValue llen(std::string_view key) const;
    [[nodiscard]] RespValue lset(std::string_view key, std::int64_t index, std::string_view value);
    [[nodiscard]] RespValue linsert(std::string_view key, bool before, std::string_view pivot, std::string_view value);
    [[nodiscard]] RespValue lindex(std::string_view key, std::int64_t index) const;
    [[nodiscard]] RespValue lrem(std::string_view key, std::int64_t count, std::string_view value);
    [[nodiscard]] RespValue sort_list(std::string_view key, bool desc = false, bool alpha = true) const;

    // Hash Commands
    [[nodiscard]] RespValue hset(std::string_view key,
                                 std::span<const std::pair<std::string_view, std::string_view>> field_vals);
    [[nodiscard]] RespValue hget(std::string_view key, std::string_view field) const;
    [[nodiscard]] RespValue hgetall(std::string_view key) const;
    [[nodiscard]] RespValue hkeys(std::string_view key) const;
    [[nodiscard]] RespValue hvals(std::string_view key) const;
    [[nodiscard]] RespValue hexists(std::string_view key, std::string_view field) const;
    [[nodiscard]] RespValue hlen(std::string_view key) const;
    [[nodiscard]] RespValue hstrlen(std::string_view key, std::string_view field) const;
    [[nodiscard]] RespValue hdel(std::string_view key, std::span<const std::string> fields);

    // Set Commands
    [[nodiscard]] RespValue sadd(std::string_view key, std::span<const std::string> members);
    [[nodiscard]] RespValue srem(std::string_view key, std::span<const std::string> members);
    [[nodiscard]] RespValue smembers(std::string_view key) const;
    [[nodiscard]] RespValue scard(std::string_view key) const;
    [[nodiscard]] RespValue sismember(std::string_view key, std::string_view member) const;
    [[nodiscard]] RespValue sdiff(std::span<const std::string> set_keys) const;
    [[nodiscard]] RespValue sinter(std::span<const std::string> set_keys) const;
    [[nodiscard]] RespValue sunion(std::span<const std::string> set_keys) const;
    [[nodiscard]] RespValue spop(std::string_view key, std::optional<std::int64_t> count = std::nullopt);

    // Sorted Set (ZSet) Commands
    [[nodiscard]] RespValue zadd(std::string_view key,
                                 std::span<const std::pair<double, std::string_view>> score_members);
    [[nodiscard]] RespValue zrange(std::string_view key, std::int64_t start, std::int64_t stop,
                                   bool with_scores = false) const;
    [[nodiscard]] RespValue zcard(std::string_view key) const;
    [[nodiscard]] RespValue zrem(std::string_view key, std::span<const std::string> members);
    [[nodiscard]] RespValue zscore(std::string_view key, std::string_view member) const;

    // Trigger an immediate active expiration sweep (useful in deterministic tests).
    std::size_t purge_expired();

    [[nodiscard]] static EpochMs now_ms() noexcept;
    [[nodiscard]] static bool glob_match(std::string_view pattern, std::string_view text) noexcept;

private:
    struct Entry {
        using Payload = std::variant<
            std::string,
            std::deque<std::string>,
            StringMap<std::string>,
            StringSet,
            ZSetData>;

        Payload data;
        std::optional<EpochMs> expire_at;

        [[nodiscard]] constexpr ValueType value_type() const noexcept {
            return static_cast<ValueType>(data.index());
        }
    };

    mutable std::shared_mutex mutex_;
    StringMap<Entry> store_;
    std::unique_ptr<IStorage> storage_;

    // C++20 cooperative background TTL reaper (automatically requests stop & joins on destruction).
    std::jthread reaper_thread_;

    [[nodiscard]] static constexpr bool is_expired(const Entry& entry, EpochMs now) noexcept {
        return entry.expire_at.has_value() && *entry.expire_at <= now;
    }

    bool erase_if_expired_locked(std::string_view key, EpochMs now);
    void erase_key_locked(std::string_view key);
    [[nodiscard]] static RespValue wrong_type_error();
};

} // namespace mini_redis
