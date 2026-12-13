#include "redis/database.hpp"

#include <algorithm>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <random>
#include <ranges>

namespace mini_redis {

namespace {

constexpr auto kReaperInterval = std::chrono::milliseconds{250};

// Clamp Redis-style inclusive [start, stop] range (supporting negative indices from the end).
// Returns std::nullopt if the resulting range is empty.
[[nodiscard]] constexpr std::optional<std::pair<std::size_t, std::size_t>>
normalize_range(std::int64_t start, std::int64_t stop, std::size_t size) noexcept {
    if (size == 0) {
        return std::nullopt;
    }
    const auto len = static_cast<std::int64_t>(size);
    if (start < 0) start += len;
    if (stop < 0)  stop += len;
    if (start < 0) start = 0;
    if (stop >= len) stop = len - 1;
    if (start > stop || start >= len) {
        return std::nullopt;
    }
    return std::pair{static_cast<std::size_t>(start), static_cast<std::size_t>(stop)};
}

[[nodiscard]] bool match_char_class(std::string_view pattern, std::size_t& p, char c) noexcept {
    ++p; // skip '['
    bool negate = false;
    if (p < pattern.size() && (pattern[p] == '^' || pattern[p] == '!')) {
        negate = true;
        ++p;
    }
    bool matched = false;
    while (p < pattern.size() && pattern[p] != ']') {
        if (pattern[p] == '\\' && p + 1 < pattern.size()) {
            ++p;
            if (pattern[p] == c) matched = true;
            ++p;
        } else if (p + 2 < pattern.size() && pattern[p + 1] == '-' && pattern[p + 2] != ']') {
            const char lo = pattern[p];
            const char hi = pattern[p + 2];
            if (static_cast<unsigned char>(c) >= static_cast<unsigned char>(lo) &&
                static_cast<unsigned char>(c) <= static_cast<unsigned char>(hi)) {
                matched = true;
            }
            p += 3;
        } else {
            if (pattern[p] == c) matched = true;
            ++p;
        }
    }
    if (p < pattern.size() && pattern[p] == ']') {
        ++p;
    }
    return negate ? !matched : matched;
}

[[nodiscard]] bool glob_match_impl(std::string_view pattern, std::size_t p,
                                   std::string_view text, std::size_t t) noexcept {
    while (p < pattern.size()) {
        switch (pattern[p]) {
            case '*': {
                while (p < pattern.size() && pattern[p] == '*') {
                    ++p;
                }
                if (p == pattern.size()) {
                    return true;
                }
                for (std::size_t i = t; i <= text.size(); ++i) {
                    if (glob_match_impl(pattern, p, text, i)) {
                        return true;
                    }
                }
                return false;
            }
            case '?': {
                if (t >= text.size()) return false;
                ++p;
                ++t;
                break;
            }
            case '[': {
                if (t >= text.size()) return false;
                std::size_t next_p = p;
                if (!match_char_class(pattern, next_p, text[t])) {
                    return false;
                }
                p = next_p;
                ++t;
                break;
            }
            case '\\': {
                if (p + 1 < pattern.size()) {
                    ++p;
                }
                if (t >= text.size() || pattern[p] != text[t]) return false;
                ++p;
                ++t;
                break;
            }
            default: {
                if (t >= text.size() || pattern[p] != text[t]) return false;
                ++p;
                ++t;
                break;
            }
        }
    }
    return t == text.size();
}

} // namespace

EpochMs Database::now_ms() noexcept {
    return std::chrono::duration_cast<EpochMs>(std::chrono::system_clock::now().time_since_epoch());
}

bool Database::glob_match(std::string_view pattern, std::string_view text) noexcept {
    return glob_match_impl(pattern, 0, text, 0);
}

RespValue Database::wrong_type_error() {
    return RespValue::error("WRONGTYPE Operation against a key holding the wrong kind of value");
}

Database::Database(std::unique_ptr<IStorage> storage) : storage_(std::move(storage)) {
    if (storage_) {
        LoadedSnapshot snap;
        storage_->load_all(snap);
        const EpochMs now = now_ms();

        auto load_map = [&](auto& src_map) {
            for (auto& [k, v] : src_map) {
                std::optional<EpochMs> exp;
                if (const auto it = snap.expirations.find(k); it != snap.expirations.end()) {
                    if (it->second <= now) {
                        storage_->delete_key(k);
                        continue; // Prune keys that expired while server was offline
                    }
                    exp = it->second;
                }
                store_.emplace(std::move(k), Entry{std::move(v), exp});
            }
        };

        load_map(snap.strings);
        load_map(snap.lists);
        load_map(snap.hashes);
        load_map(snap.sets);
        load_map(snap.zsets);
    }

    // C++20 std::jthread with cooperative std::stop_token + std::condition_variable_any.
    reaper_thread_ = std::jthread([this](std::stop_token stop_tok) {
        std::mutex wait_mtx;
        std::condition_variable_any wait_cv;
        std::unique_lock lk(wait_mtx);
        while (!stop_tok.stop_requested()) {
            wait_cv.wait_for(lk, stop_tok, kReaperInterval, [] { return false; });
            if (stop_tok.stop_requested()) {
                break;
            }
            lk.unlock();
            purge_expired();
            lk.lock();
        }
    });
}

Database::~Database() = default; // std::jthread automatically requests stop & joins cleanly.

bool Database::erase_if_expired_locked(std::string_view key, EpochMs now) {
    if (const auto it = store_.find(key); it != store_.end() && is_expired(it->second, now)) {
        store_.erase(it);
        if (storage_) {
            storage_->delete_key(key);
        }
        return true;
    }
    return false;
}

void Database::erase_key_locked(std::string_view key) {
    if (const auto it = store_.find(key); it != store_.end()) {
        store_.erase(it);
    }
    if (storage_) {
        storage_->delete_key(key);
    }
}

std::size_t Database::purge_expired() {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    std::vector<std::string> expired;
    for (const auto& [k, entry] : store_) {
        if (is_expired(entry, now)) {
            expired.push_back(k);
        }
    }
    for (const auto& k : expired) {
        erase_key_locked(k);
    }
    return expired.size();
}

// ============================================================================
// General & Key Management
// ============================================================================

std::vector<std::string> Database::keys(std::string_view pattern) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    std::vector<std::string> expired;
    std::vector<std::string> matched;
    for (const auto& [k, entry] : store_) {
        if (is_expired(entry, now)) {
            expired.push_back(k);
        } else if (glob_match(pattern, k)) {
            matched.push_back(k);
        }
    }
    for (const auto& k : expired) {
        erase_key_locked(k);
    }
    std::ranges::sort(matched);
    return matched;
}

std::int64_t Database::del(std::span<const std::string> keys_to_del) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    std::int64_t removed = 0;
    for (std::string_view k : keys_to_del) {
        if (const auto it = store_.find(k); it != store_.end()) {
            const bool live = !is_expired(it->second, now);
            store_.erase(it);
            if (storage_) {
                storage_->delete_key(k);
            }
            if (live) {
                ++removed;
            }
        }
    }
    return removed;
}

std::int64_t Database::exists(std::span<const std::string> keys_to_check) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    std::int64_t count = 0;
    for (std::string_view k : keys_to_check) {
        if (const auto it = store_.find(k); it != store_.end() && !is_expired(it->second, now)) {
            ++count;
        }
    }
    return count;
}

std::string_view Database::type(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return "none";
    }
    return value_type_to_string(it->second.value_type());
}

std::int64_t Database::dbsize() const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    return std::ranges::count_if(store_, [now](const auto& kv) {
        return !is_expired(kv.second, now);
    });
}

void Database::flushall() {
    std::unique_lock lock(mutex_);
    store_.clear();
    if (storage_) {
        storage_->flush_all();
    }
}

bool Database::expire(std::string_view key, std::chrono::seconds ttl) {
    constexpr std::int64_t kMaxSec = std::numeric_limits<std::int64_t>::max() / 1000;
    if (ttl.count() > kMaxSec) {
        return pexpire(key, std::chrono::milliseconds{std::numeric_limits<std::int64_t>::max() / 2});
    }
    return pexpire(key, std::chrono::duration_cast<std::chrono::milliseconds>(ttl));
}

bool Database::pexpire(std::string_view key, std::chrono::milliseconds ttl) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    if (erase_if_expired_locked(key, now)) {
        return false;
    }
    const auto it = store_.find(key);
    if (it == store_.end()) {
        return false;
    }
    if (ttl.count() <= 0) {
        erase_key_locked(key);
        return true;
    }
    const std::int64_t deadline = (ttl.count() > std::numeric_limits<std::int64_t>::max() - now.count())
                                      ? std::numeric_limits<std::int64_t>::max()
                                      : (now.count() + ttl.count());
    it->second.expire_at = EpochMs{deadline};
    if (storage_) {
        storage_->set_expiration(key, it->second.expire_at);
    }
    return true;
}

std::int64_t Database::ttl(std::string_view key) const {
    const std::int64_t ms = pttl(key);
    return (ms < 0) ? ms : (ms + 500) / 1000;
}

std::int64_t Database::pttl(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return -2;
    }
    if (!it->second.expire_at) {
        return -1;
    }
    const std::int64_t rem = (*it->second.expire_at - now).count();
    return rem > 0 ? rem : 0;
}

bool Database::persist(std::string_view key) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    if (erase_if_expired_locked(key, now)) {
        return false;
    }
    const auto it = store_.find(key);
    if (it == store_.end() || !it->second.expire_at) {
        return false;
    }
    it->second.expire_at.reset();
    if (storage_) {
        storage_->set_expiration(key, std::nullopt);
    }
    return true;
}

// ============================================================================
// String Commands
// ============================================================================

bool Database::set(std::string_view key, std::string_view value, const SetOptions& opts) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    const bool exists_now = (it != store_.end());
    if ((opts.nx && exists_now) || (opts.xx && !exists_now)) {
        return false;
    }

    std::optional<EpochMs> exp;
    if (opts.ttl) {
        exp = now + *opts.ttl;
    }

    if (it != store_.end()) {
        it->second = Entry{std::string{value}, exp};
    } else {
        store_.emplace(std::string{key}, Entry{std::string{value}, exp});
    }
    if (storage_) {
        storage_->save_string(key, value, exp);
    }
    return true;
}

RespValue Database::get(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::null_bulk();
    }
    const auto* s = std::get_if<std::string>(&it->second.data);
    return s ? RespValue::bulk_string(*s) : wrong_type_error();
}

RespValue Database::getrange(std::string_view key, std::int64_t start, std::int64_t end) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::bulk_string("");
    }
    const auto* s = std::get_if<std::string>(&it->second.data);
    if (!s) {
        return wrong_type_error();
    }
    const auto range = normalize_range(start, end, s->size());
    if (!range) {
        return RespValue::bulk_string("");
    }
    return RespValue::bulk_string(std::string_view{*s}.substr(range->first, range->second - range->first + 1));
}

RespValue Database::incrby(std::string_view key, std::int64_t delta) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    std::int64_t current_val = 0;
    std::optional<EpochMs> exp;
    auto it = store_.find(key);
    if (it != store_.end()) {
        const auto* s = std::get_if<std::string>(&it->second.data);
        if (!s) {
            return wrong_type_error();
        }
        const auto parsed = parse_int64_exact(*s);
        if (!parsed) {
            return RespValue::error("ERR value is not an integer or out of range");
        }
        current_val = *parsed;
        exp = it->second.expire_at;
    }

    if ((delta > 0 && current_val > std::numeric_limits<std::int64_t>::max() - delta) ||
        (delta < 0 && current_val < std::numeric_limits<std::int64_t>::min() - delta)) {
        return RespValue::error("ERR increment or decrement would overflow");
    }

    const std::int64_t updated = current_val + delta;
    std::string updated_str = format_int64(updated);
    if (it != store_.end()) {
        it->second.data = updated_str;
    } else {
        store_.emplace(std::string{key}, Entry{updated_str, exp});
    }
    if (storage_) {
        storage_->save_string(key, updated_str, exp);
    }
    return RespValue::integer_val(updated);
}

RespValue Database::append(std::string_view key, std::string_view suffix) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        store_.emplace(std::string{key}, Entry{std::string{suffix}, std::nullopt});
        if (storage_) {
            storage_->save_string(key, suffix, std::nullopt);
        }
        return RespValue::integer_val(static_cast<std::int64_t>(suffix.size()));
    }
    auto* s = std::get_if<std::string>(&it->second.data);
    if (!s) {
        return wrong_type_error();
    }
    s->append(suffix);
    if (storage_) {
        storage_->save_string(key, *s, it->second.expire_at);
    }
    return RespValue::integer_val(static_cast<std::int64_t>(s->size()));
}

RespValue Database::strlen(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* s = std::get_if<std::string>(&it->second.data);
    return s ? RespValue::integer_val(static_cast<std::int64_t>(s->size())) : wrong_type_error();
}

void Database::mset(std::span<const std::pair<std::string_view, std::string_view>> pairs) {
    std::unique_lock lock(mutex_);
    for (const auto& [k, v] : pairs) {
        if (const auto it = store_.find(k); it != store_.end()) {
            it->second = Entry{std::string{v}, std::nullopt};
        } else {
            store_.emplace(std::string{k}, Entry{std::string{v}, std::nullopt});
        }
        if (storage_) {
            storage_->save_string(k, v, std::nullopt);
        }
    }
}

RespValue Database::mget(std::span<const std::string> keys_to_get) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    std::vector<RespValue> res;
    res.reserve(keys_to_get.size());
    for (std::string_view k : keys_to_get) {
        const auto it = store_.find(k);
        if (it == store_.end() || is_expired(it->second, now)) {
            res.push_back(RespValue::null_bulk());
        } else if (const auto* s = std::get_if<std::string>(&it->second.data)) {
            res.push_back(RespValue::bulk_string(*s));
        } else {
            res.push_back(RespValue::null_bulk());
        }
    }
    return RespValue::array_val(std::move(res));
}

// ============================================================================
// List Commands
// ============================================================================

RespValue Database::lpush(std::string_view key, std::span<const std::string> values, bool only_if_exists) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    auto it = store_.find(key);
    if (it == store_.end()) {
        if (only_if_exists) {
            return RespValue::integer_val(0);
        }
        it = store_.emplace(std::string{key}, Entry{std::deque<std::string>{}, std::nullopt}).first;
    }
    auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    for (const auto& v : values) {
        lst->push_front(v);
    }
    if (storage_) {
        storage_->save_list(key, *lst, it->second.expire_at);
    }
    return RespValue::integer_val(static_cast<std::int64_t>(lst->size()));
}

RespValue Database::rpush(std::string_view key, std::span<const std::string> values, bool only_if_exists) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    auto it = store_.find(key);
    if (it == store_.end()) {
        if (only_if_exists) {
            return RespValue::integer_val(0);
        }
        it = store_.emplace(std::string{key}, Entry{std::deque<std::string>{}, std::nullopt}).first;
    }
    auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    for (const auto& v : values) {
        lst->push_back(v);
    }
    if (storage_) {
        storage_->save_list(key, *lst, it->second.expire_at);
    }
    return RespValue::integer_val(static_cast<std::int64_t>(lst->size()));
}

RespValue Database::lpop(std::string_view key, std::optional<std::int64_t> count) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::null_bulk();
    }
    auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    if (lst->empty()) {
        return RespValue::null_bulk();
    }

    if (!count) {
        std::string val = std::move(lst->front());
        lst->pop_front();
        if (lst->empty()) {
            erase_key_locked(key);
        } else if (storage_) {
            storage_->save_list(key, *lst, it->second.expire_at);
        }
        return RespValue::bulk_string(std::move(val));
    }

    if (*count < 0) {
        return RespValue::error("ERR value is out of range, must be positive");
    }
    const auto n = std::min<std::size_t>(static_cast<std::size_t>(*count), lst->size());
    std::vector<RespValue> popped;
    popped.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        popped.push_back(RespValue::bulk_string(std::move(lst->front())));
        lst->pop_front();
    }
    if (lst->empty()) {
        erase_key_locked(key);
    } else if (n > 0 && storage_) {
        storage_->save_list(key, *lst, it->second.expire_at);
    }
    return RespValue::array_val(std::move(popped));
}

RespValue Database::rpop(std::string_view key, std::optional<std::int64_t> count) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::null_bulk();
    }
    auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    if (lst->empty()) {
        return RespValue::null_bulk();
    }

    if (!count) {
        std::string val = std::move(lst->back());
        lst->pop_back();
        if (lst->empty()) {
            erase_key_locked(key);
        } else if (storage_) {
            storage_->save_list(key, *lst, it->second.expire_at);
        }
        return RespValue::bulk_string(std::move(val));
    }

    if (*count < 0) {
        return RespValue::error("ERR value is out of range, must be positive");
    }
    const auto n = std::min<std::size_t>(static_cast<std::size_t>(*count), lst->size());
    std::vector<RespValue> popped;
    popped.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        popped.push_back(RespValue::bulk_string(std::move(lst->back())));
        lst->pop_back();
    }
    if (lst->empty()) {
        erase_key_locked(key);
    } else if (n > 0 && storage_) {
        storage_->save_list(key, *lst, it->second.expire_at);
    }
    return RespValue::array_val(std::move(popped));
}

RespValue Database::lrange(std::string_view key, std::int64_t start, std::int64_t stop) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::array_val({});
    }
    const auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    const auto range = normalize_range(start, stop, lst->size());
    if (!range) {
        return RespValue::array_val({});
    }
    std::vector<RespValue> out;
    out.reserve(range->second - range->first + 1);
    for (std::size_t i = range->first; i <= range->second; ++i) {
        out.push_back(RespValue::bulk_string((*lst)[i]));
    }
    return RespValue::array_val(std::move(out));
}

RespValue Database::llen(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    return lst ? RespValue::integer_val(static_cast<std::int64_t>(lst->size())) : wrong_type_error();
}

RespValue Database::lset(std::string_view key, std::int64_t index, std::string_view value) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::error("ERR no such key");
    }
    auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    const auto len = static_cast<std::int64_t>(lst->size());
    if (index < 0) index += len;
    if (index < 0 || index >= len) {
        return RespValue::error("ERR index out of range");
    }
    (*lst)[static_cast<std::size_t>(index)] = std::string{value};
    if (storage_) {
        storage_->save_list(key, *lst, it->second.expire_at);
    }
    return RespValue::simple_string("OK");
}

RespValue Database::linsert(std::string_view key, bool before, std::string_view pivot, std::string_view value) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::integer_val(0);
    }
    auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    auto pos = std::ranges::find(*lst, pivot);
    if (pos == lst->end()) {
        return RespValue::integer_val(-1);
    }
    if (!before) {
        ++pos;
    }
    lst->emplace(pos, value);
    if (storage_) {
        storage_->save_list(key, *lst, it->second.expire_at);
    }
    return RespValue::integer_val(static_cast<std::int64_t>(lst->size()));
}

RespValue Database::lindex(std::string_view key, std::int64_t index) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::null_bulk();
    }
    const auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }
    const auto len = static_cast<std::int64_t>(lst->size());
    if (index < 0) index += len;
    if (index < 0 || index >= len) {
        return RespValue::null_bulk();
    }
    return RespValue::bulk_string((*lst)[static_cast<std::size_t>(index)]);
}

RespValue Database::lrem(std::string_view key, std::int64_t count, std::string_view value) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::integer_val(0);
    }
    auto* lst = std::get_if<std::deque<std::string>>(&it->second.data);
    if (!lst) {
        return wrong_type_error();
    }

    std::uint64_t removed = 0;
    if (count == 0) {
        removed = static_cast<std::uint64_t>(std::erase(*lst, value));
    } else if (count > 0) {
        const auto limit = static_cast<std::uint64_t>(count);
        for (auto iter = lst->begin(); iter != lst->end() && removed < limit;) {
            if (*iter == value) {
                iter = lst->erase(iter);
                ++removed;
            } else {
                ++iter;
            }
        }
    } else {
        // Safe unsigned magnitude avoids signed overflow if count == INT64_MIN.
        const auto limit = static_cast<std::uint64_t>(-(count + 1)) + 1ULL;
        for (auto riter = lst->rbegin(); riter != lst->rend() && removed < limit;) {
            if (*riter == value) {
                riter = std::reverse_iterator(lst->erase(std::next(riter).base()));
                ++removed;
            } else {
                ++riter;
            }
        }
    }

    if (removed > 0) {
        if (lst->empty()) {
            erase_key_locked(key);
        } else if (storage_) {
            storage_->save_list(key, *lst, it->second.expire_at);
        }
    }
    return RespValue::integer_val(static_cast<std::int64_t>(removed));
}

RespValue Database::sort_list(std::string_view key, bool desc, bool alpha) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::array_val({});
    }

    std::vector<std::string> items;
    const bool valid_type = std::visit(Overloaded{
        [&](const std::deque<std::string>& lst) {
            items.assign(lst.begin(), lst.end());
            return true;
        },
        [&](const StringSet& st) {
            items.assign(st.begin(), st.end());
            return true;
        },
        [](const auto&) { return false; }
    }, it->second.data);

    if (!valid_type) {
        return wrong_type_error();
    }

    if (!alpha) {
        std::vector<std::pair<double, std::string>> numeric;
        numeric.reserve(items.size());
        for (auto& s : items) {
            const auto d = parse_double_exact(s);
            if (!d) {
                return RespValue::error("ERR One or more scores can't be converted into double");
            }
            numeric.emplace_back(*d, std::move(s));
        }
        std::ranges::sort(numeric, [desc](const auto& a, const auto& b) {
            return desc ? (a.first > b.first) : (a.first < b.first);
        });
        std::vector<RespValue> res;
        res.reserve(numeric.size());
        for (auto& [_, s] : numeric) {
            res.push_back(RespValue::bulk_string(std::move(s)));
        }
        return RespValue::array_val(std::move(res));
    }

    std::ranges::sort(items, [desc](std::string_view a, std::string_view b) {
        return desc ? (a > b) : (a < b);
    });
    std::vector<RespValue> res;
    res.reserve(items.size());
    for (auto& s : items) {
        res.push_back(RespValue::bulk_string(std::move(s)));
    }
    return RespValue::array_val(std::move(res));
}

// ============================================================================
// Hash Commands
// ============================================================================

RespValue Database::hset(std::string_view key,
                         std::span<const std::pair<std::string_view, std::string_view>> field_vals) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    auto it = store_.find(key);
    if (it == store_.end()) {
        it = store_.emplace(std::string{key}, Entry{StringMap<std::string>{}, std::nullopt}).first;
    }
    auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    if (!h) {
        return wrong_type_error();
    }

    std::int64_t newly_added = 0;
    for (const auto& [f, v] : field_vals) {
        if (const auto fit = h->find(f); fit != h->end()) {
            fit->second = std::string{v};
        } else {
            h->emplace(std::string{f}, std::string{v});
            ++newly_added;
        }
    }
    if (storage_) {
        storage_->save_hash_fields(key, field_vals, it->second.expire_at);
    }
    return RespValue::integer_val(newly_added);
}

RespValue Database::hget(std::string_view key, std::string_view field) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::null_bulk();
    }
    const auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    if (!h) {
        return wrong_type_error();
    }
    const auto fit = h->find(field);
    return (fit != h->end()) ? RespValue::bulk_string(fit->second) : RespValue::null_bulk();
}

RespValue Database::hgetall(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::array_val({});
    }
    const auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    if (!h) {
        return wrong_type_error();
    }
    std::vector<std::string_view> sorted_fields;
    sorted_fields.reserve(h->size());
    for (const auto& [f, _] : *h) {
        sorted_fields.emplace_back(f);
    }
    std::ranges::sort(sorted_fields);

    std::vector<RespValue> res;
    res.reserve(sorted_fields.size() * 2);
    for (const std::string_view f : sorted_fields) {
        res.push_back(RespValue::bulk_string(f));
        res.push_back(RespValue::bulk_string(h->find(f)->second));
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::hkeys(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::array_val({});
    }
    const auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    if (!h) {
        return wrong_type_error();
    }
    std::vector<std::string_view> sorted_fields;
    sorted_fields.reserve(h->size());
    for (const auto& [f, _] : *h) {
        sorted_fields.emplace_back(f);
    }
    std::ranges::sort(sorted_fields);

    std::vector<RespValue> res;
    res.reserve(sorted_fields.size());
    for (const std::string_view f : sorted_fields) {
        res.push_back(RespValue::bulk_string(f));
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::hvals(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::array_val({});
    }
    const auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    if (!h) {
        return wrong_type_error();
    }
    std::vector<std::string_view> sorted_fields;
    sorted_fields.reserve(h->size());
    for (const auto& [f, _] : *h) {
        sorted_fields.emplace_back(f);
    }
    std::ranges::sort(sorted_fields);

    std::vector<RespValue> res;
    res.reserve(sorted_fields.size());
    for (const std::string_view f : sorted_fields) {
        res.push_back(RespValue::bulk_string(h->find(f)->second));
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::hexists(std::string_view key, std::string_view field) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    return h ? RespValue::integer_val(h->contains(field) ? 1 : 0) : wrong_type_error();
}

RespValue Database::hlen(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    return h ? RespValue::integer_val(static_cast<std::int64_t>(h->size())) : wrong_type_error();
}

RespValue Database::hstrlen(std::string_view key, std::string_view field) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    if (!h) {
        return wrong_type_error();
    }
    const auto fit = h->find(field);
    return RespValue::integer_val(fit != h->end() ? static_cast<std::int64_t>(fit->second.size()) : 0);
}

RespValue Database::hdel(std::string_view key, std::span<const std::string> fields) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::integer_val(0);
    }
    auto* h = std::get_if<StringMap<std::string>>(&it->second.data);
    if (!h) {
        return wrong_type_error();
    }

    std::vector<std::string_view> removed_fields;
    removed_fields.reserve(fields.size());
    for (std::string_view f : fields) {
        if (const auto fit = h->find(f); fit != h->end()) {
            h->erase(fit);
            removed_fields.push_back(f);
        }
    }
    if (!removed_fields.empty()) {
        if (h->empty()) {
            erase_key_locked(key);
        } else if (storage_) {
            storage_->delete_hash_fields(key, removed_fields);
        }
    }
    return RespValue::integer_val(static_cast<std::int64_t>(removed_fields.size()));
}

// ============================================================================
// Set Commands
// ============================================================================

RespValue Database::sadd(std::string_view key, std::span<const std::string> members) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    auto it = store_.find(key);
    if (it == store_.end()) {
        it = store_.emplace(std::string{key}, Entry{StringSet{}, std::nullopt}).first;
    }
    auto* st = std::get_if<StringSet>(&it->second.data);
    if (!st) {
        return wrong_type_error();
    }

    std::vector<std::string_view> added;
    added.reserve(members.size());
    for (const auto& m : members) {
        if (st->emplace(m).second) {
            added.emplace_back(m);
        }
    }
    if (!added.empty() && storage_) {
        storage_->save_set_members(key, added, it->second.expire_at);
    }
    return RespValue::integer_val(static_cast<std::int64_t>(added.size()));
}

RespValue Database::srem(std::string_view key, std::span<const std::string> members) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::integer_val(0);
    }
    auto* st = std::get_if<StringSet>(&it->second.data);
    if (!st) {
        return wrong_type_error();
    }

    std::vector<std::string_view> removed;
    removed.reserve(members.size());
    for (std::string_view m : members) {
        if (const auto mit = st->find(m); mit != st->end()) {
            st->erase(mit);
            removed.push_back(m);
        }
    }
    if (!removed.empty()) {
        if (st->empty()) {
            erase_key_locked(key);
        } else if (storage_) {
            storage_->delete_set_members(key, removed);
        }
    }
    return RespValue::integer_val(static_cast<std::int64_t>(removed.size()));
}

RespValue Database::smembers(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::array_val({});
    }
    const auto* st = std::get_if<StringSet>(&it->second.data);
    if (!st) {
        return wrong_type_error();
    }
    std::vector<std::string_view> sorted(st->begin(), st->end());
    std::ranges::sort(sorted);
    std::vector<RespValue> res;
    res.reserve(sorted.size());
    for (const std::string_view m : sorted) {
        res.push_back(RespValue::bulk_string(m));
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::scard(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* st = std::get_if<StringSet>(&it->second.data);
    return st ? RespValue::integer_val(static_cast<std::int64_t>(st->size())) : wrong_type_error();
}

RespValue Database::sismember(std::string_view key, std::string_view member) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* st = std::get_if<StringSet>(&it->second.data);
    return st ? RespValue::integer_val(st->contains(member) ? 1 : 0) : wrong_type_error();
}

RespValue Database::sdiff(std::span<const std::string> set_keys) const {
    std::shared_lock lock(mutex_);
    if (set_keys.empty()) {
        return RespValue::array_val({});
    }
    const EpochMs now = now_ms();
    const auto it0 = store_.find(set_keys[0]);
    if (it0 == store_.end() || is_expired(it0->second, now)) {
        return RespValue::array_val({});
    }
    const auto* base = std::get_if<StringSet>(&it0->second.data);
    if (!base) {
        return wrong_type_error();
    }

    std::vector<const StringSet*> others;
    others.reserve(set_keys.size() - 1);
    for (std::string_view k : set_keys.subspan(1)) {
        if (const auto it = store_.find(k); it != store_.end() && !is_expired(it->second, now)) {
            const auto* s = std::get_if<StringSet>(&it->second.data);
            if (!s) {
                return wrong_type_error();
            }
            others.push_back(s);
        }
    }

    std::vector<std::string_view> diff;
    for (const auto& m : *base) {
        if (std::ranges::none_of(others, [&](const StringSet* o) { return o->contains(m); })) {
            diff.emplace_back(m);
        }
    }
    std::ranges::sort(diff);
    std::vector<RespValue> res;
    res.reserve(diff.size());
    for (const std::string_view m : diff) {
        res.push_back(RespValue::bulk_string(m));
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::sinter(std::span<const std::string> set_keys) const {
    std::shared_lock lock(mutex_);
    if (set_keys.empty()) {
        return RespValue::array_val({});
    }
    const EpochMs now = now_ms();
    std::vector<const StringSet*> sets;
    sets.reserve(set_keys.size());
    for (std::string_view k : set_keys) {
        const auto it = store_.find(k);
        if (it == store_.end() || is_expired(it->second, now)) {
            return RespValue::array_val({});
        }
        const auto* s = std::get_if<StringSet>(&it->second.data);
        if (!s) {
            return wrong_type_error();
        }
        sets.push_back(s);
    }

    std::ranges::sort(sets, {}, &StringSet::size);
    const auto remaining = std::span{sets}.subspan(1);
    std::vector<std::string_view> inter;
    for (const auto& m : *sets[0]) {
        if (std::ranges::all_of(remaining, [&](const StringSet* s) { return s->contains(m); })) {
            inter.emplace_back(m);
        }
    }
    std::ranges::sort(inter);
    std::vector<RespValue> res;
    res.reserve(inter.size());
    for (const std::string_view m : inter) {
        res.push_back(RespValue::bulk_string(m));
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::sunion(std::span<const std::string> set_keys) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    std::vector<std::string_view> combined;
    for (std::string_view k : set_keys) {
        if (const auto it = store_.find(k); it != store_.end() && !is_expired(it->second, now)) {
            const auto* s = std::get_if<StringSet>(&it->second.data);
            if (!s) {
                return wrong_type_error();
            }
            for (const auto& m : *s) {
                combined.emplace_back(m);
            }
        }
    }
    std::ranges::sort(combined);
    const auto [first, last] = std::ranges::unique(combined);
    combined.erase(first, last);

    std::vector<RespValue> res;
    res.reserve(combined.size());
    for (const std::string_view m : combined) {
        res.push_back(RespValue::bulk_string(m));
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::spop(std::string_view key, std::optional<std::int64_t> count) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return count ? RespValue::array_val({}) : RespValue::null_bulk();
    }
    auto* st = std::get_if<StringSet>(&it->second.data);
    if (!st) {
        return wrong_type_error();
    }
    if (st->empty()) {
        return count ? RespValue::array_val({}) : RespValue::null_bulk();
    }

    thread_local std::mt19937_64 rng{std::random_device{}()};

    auto pop_random_one = [&]() -> std::string {
        std::uniform_int_distribution<std::size_t> dist(0, st->size() - 1);
        auto iter = st->begin();
        std::advance(iter, static_cast<std::ptrdiff_t>(dist(rng)));
        auto node = st->extract(iter); // C++17+ zero-copy node extraction!
        return std::move(node.value());
    };

    if (!count) {
        std::string val = pop_random_one();
        if (st->empty()) {
            erase_key_locked(key);
        } else if (storage_) {
            const std::string_view sv = val;
            storage_->delete_set_members(key, std::span{&sv, 1});
        }
        return RespValue::bulk_string(std::move(val));
    }

    if (*count < 0) {
        return RespValue::error("ERR value is out of range, must be positive");
    }
    const auto n = std::min<std::size_t>(static_cast<std::size_t>(*count), st->size());
    std::vector<std::string> popped_owned;
    std::vector<std::string_view> popped_views;
    std::vector<RespValue> popped_resp;
    popped_owned.reserve(n);
    popped_views.reserve(n);
    popped_resp.reserve(n);

    for (std::size_t i = 0; i < n; ++i) {
        popped_owned.push_back(pop_random_one());
    }
    for (const auto& s : popped_owned) {
        popped_views.emplace_back(s);
    }
    if (st->empty()) {
        erase_key_locked(key);
    } else if (!popped_views.empty() && storage_) {
        storage_->delete_set_members(key, popped_views);
    }
    for (auto& s : popped_owned) {
        popped_resp.push_back(RespValue::bulk_string(std::move(s)));
    }
    return RespValue::array_val(std::move(popped_resp));
}

// ============================================================================
// Sorted Set (ZSet) Commands
// ============================================================================

RespValue Database::zadd(std::string_view key,
                         std::span<const std::pair<double, std::string_view>> score_members) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    auto it = store_.find(key);
    if (it == store_.end()) {
        it = store_.emplace(std::string{key}, Entry{ZSetData{}, std::nullopt}).first;
    }
    auto* zs = std::get_if<ZSetData>(&it->second.data);
    if (!zs) {
        return wrong_type_error();
    }

    std::int64_t newly_added = 0;
    std::vector<std::pair<std::string_view, double>> to_persist;
    to_persist.reserve(score_members.size());
    for (const auto& [score, member] : score_members) {
        if (zs->upsert(member, score)) {
            ++newly_added;
        }
        to_persist.emplace_back(member, score);
    }
    if (storage_) {
        storage_->save_zset_members(key, to_persist, it->second.expire_at);
    }
    return RespValue::integer_val(newly_added);
}

RespValue Database::zrange(std::string_view key, std::int64_t start, std::int64_t stop,
                           bool with_scores) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::array_val({});
    }
    const auto* zs = std::get_if<ZSetData>(&it->second.data);
    if (!zs) {
        return wrong_type_error();
    }

    const auto range = normalize_range(start, stop, zs->size());
    if (!range) {
        return RespValue::array_val({});
    }

    std::vector<RespValue> res;
    res.reserve((range->second - range->first + 1) * (with_scores ? 2u : 1u));
    std::size_t idx = 0;
    for (const auto& [score, member] : zs->ordered) {
        if (idx > range->second) {
            break;
        }
        if (idx >= range->first) {
            res.push_back(RespValue::bulk_string(member));
            if (with_scores) {
                res.push_back(RespValue::bulk_string(format_double_compact(score)));
            }
        }
        ++idx;
    }
    return RespValue::array_val(std::move(res));
}

RespValue Database::zcard(std::string_view key) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::integer_val(0);
    }
    const auto* zs = std::get_if<ZSetData>(&it->second.data);
    return zs ? RespValue::integer_val(static_cast<std::int64_t>(zs->size())) : wrong_type_error();
}

RespValue Database::zrem(std::string_view key, std::span<const std::string> members) {
    std::unique_lock lock(mutex_);
    const EpochMs now = now_ms();
    erase_if_expired_locked(key, now);

    const auto it = store_.find(key);
    if (it == store_.end()) {
        return RespValue::integer_val(0);
    }
    auto* zs = std::get_if<ZSetData>(&it->second.data);
    if (!zs) {
        return wrong_type_error();
    }

    std::vector<std::string_view> removed;
    removed.reserve(members.size());
    for (std::string_view m : members) {
        if (zs->erase(m)) {
            removed.push_back(m);
        }
    }
    if (!removed.empty()) {
        if (zs->empty()) {
            erase_key_locked(key);
        } else if (storage_) {
            storage_->delete_zset_members(key, removed);
        }
    }
    return RespValue::integer_val(static_cast<std::int64_t>(removed.size()));
}

RespValue Database::zscore(std::string_view key, std::string_view member) const {
    std::shared_lock lock(mutex_);
    const EpochMs now = now_ms();
    const auto it = store_.find(key);
    if (it == store_.end() || is_expired(it->second, now)) {
        return RespValue::null_bulk();
    }
    const auto* zs = std::get_if<ZSetData>(&it->second.data);
    if (!zs) {
        return wrong_type_error();
    }
    const auto mit = zs->member_to_score.find(member);
    return (mit != zs->member_to_score.end())
               ? RespValue::bulk_string(format_double_compact(mit->second))
               : RespValue::null_bulk();
}

} // namespace mini_redis
