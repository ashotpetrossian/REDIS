#include "redis/command_dispatcher.hpp"
#include "redis/types.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mini_redis {

namespace {

[[nodiscard]] RespValue wrong_arity(std::string_view cmd) {
    return RespValue::error("ERR wrong number of arguments for '" + std::string{cmd} + "' command");
}

[[nodiscard]] RespValue invalid_int_err() {
    return RespValue::error("ERR value is not an integer or out of range");
}

} // namespace

std::string CommandDispatcher::to_upper(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return out;
}

CommandDispatcher::CommandDispatcher(Database& db) : db_(db) {
    register_commands();
}

RespValue CommandDispatcher::execute(std::span<const std::string> args) {
    if (args.empty()) {
        return RespValue::error("ERR empty command");
    }

    // Fast path: stack-allocated uppercase buffer avoids heap allocation for normal command names.
    char stack_buf[32];
    std::string_view cmd_view;
    std::string heap_cmd;
    if (args[0].size() <= sizeof(stack_buf)) {
        for (std::size_t i = 0; i < args[0].size(); ++i) {
            stack_buf[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(args[0][i])));
        }
        cmd_view = std::string_view{stack_buf, args[0].size()};
    } else {
        heap_cmd = to_upper(args[0]);
        cmd_view = heap_cmd;
    }

    const auto it = handlers_.find(cmd_view);
    if (it == handlers_.end()) {
        return RespValue::error("ERR unknown command '" + args[0] + "'");
    }
    try {
        return it->second(args);
    } catch (const std::exception& ex) {
        return RespValue::error(std::string("ERR internal error: ") + ex.what());
    }
}

void CommandDispatcher::register_commands() {
    // ========================================================================
    // General & Key Management
    // ========================================================================
    handlers_["PING"] = [](std::span<const std::string> args) -> RespValue {
        if (args.size() == 1) return RespValue::simple_string("PONG");
        if (args.size() == 2) return RespValue::bulk_string(args[1]);
        return wrong_arity("ping");
    };

    handlers_["ECHO"] = [](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("echo");
        return RespValue::bulk_string(args[1]);
    };

    handlers_["QUIT"] = [](std::span<const std::string> args) -> RespValue {
        if (args.size() != 1) return wrong_arity("quit");
        return RespValue::simple_string("OK");
    };

    handlers_["EXIT"] = handlers_["QUIT"];

    handlers_["KEYS"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("keys");
        auto ks = db_.keys(args[1]);
        std::vector<RespValue> arr;
        arr.reserve(ks.size());
        for (auto& k : ks) arr.push_back(RespValue::bulk_string(std::move(k)));
        return RespValue::array_val(std::move(arr));
    };

    handlers_["KEYS*"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 1) return wrong_arity("keys*");
        auto ks = db_.keys("*");
        std::vector<RespValue> arr;
        arr.reserve(ks.size());
        for (auto& k : ks) arr.push_back(RespValue::bulk_string(std::move(k)));
        return RespValue::array_val(std::move(arr));
    };

    handlers_["FLUSHALL"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 1) return wrong_arity("flushall");
        db_.flushall();
        return RespValue::simple_string("OK");
    };

    handlers_["DBSIZE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 1) return wrong_arity("dbsize");
        return RespValue::integer_val(db_.dbsize());
    };

    handlers_["TYPE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("type");
        return RespValue::simple_string(db_.type(args[1]));
    };

    handlers_["EXISTS"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 2) return wrong_arity("exists");
        return RespValue::integer_val(db_.exists(args.subspan(1)));
    };

    handlers_["DEL"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 2) return wrong_arity("del");
        return RespValue::integer_val(db_.del(args.subspan(1)));
    };

    handlers_["EXPIRE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("expire");
        const auto sec = parse_int64_exact(args[2]);
        if (!sec) return invalid_int_err();
        return RespValue::integer_val(db_.expire(args[1], std::chrono::seconds{*sec}) ? 1 : 0);
    };

    handlers_["PEXPIRE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("pexpire");
        const auto ms = parse_int64_exact(args[2]);
        if (!ms) return invalid_int_err();
        return RespValue::integer_val(db_.pexpire(args[1], std::chrono::milliseconds{*ms}) ? 1 : 0);
    };

    handlers_["TTL"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("ttl");
        return RespValue::integer_val(db_.ttl(args[1]));
    };

    handlers_["PTTL"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("pttl");
        return RespValue::integer_val(db_.pttl(args[1]));
    };

    handlers_["PERSIST"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("persist");
        return RespValue::integer_val(db_.persist(args[1]) ? 1 : 0);
    };

    handlers_["COMMAND"] = [](std::span<const std::string>) -> RespValue {
        // Allows official redis-cli to complete its startup handshake cleanly.
        return RespValue::array_val({});
    };

    // ========================================================================
    // String Commands
    // ========================================================================
    handlers_["SET"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("set");
        SetOptions opts;
        bool has_ttl_opt = false;
        for (std::size_t i = 3; i < args.size(); ++i) {
            const std::string opt = to_upper(args[i]);
            if (opt == "EX") {
                if (i + 1 >= args.size() || has_ttl_opt) return RespValue::error("ERR syntax error");
                const auto sec = parse_int64_exact(args[++i]);
                if (!sec) return invalid_int_err();
                if (*sec <= 0) return RespValue::error("ERR invalid expire time in 'set' command");
                constexpr std::int64_t kMaxSec = std::numeric_limits<std::int64_t>::max() / 1000;
                if (*sec > kMaxSec) return RespValue::error("ERR invalid expire time in 'set' command");
                opts.ttl = std::chrono::seconds{*sec};
                has_ttl_opt = true;
            } else if (opt == "PX") {
                if (i + 1 >= args.size() || has_ttl_opt) return RespValue::error("ERR syntax error");
                const auto ms = parse_int64_exact(args[++i]);
                if (!ms) return invalid_int_err();
                if (*ms <= 0) return RespValue::error("ERR invalid expire time in 'set' command");
                opts.ttl = std::chrono::milliseconds{*ms};
                has_ttl_opt = true;
            } else if (opt == "NX") {
                opts.nx = true;
            } else if (opt == "XX") {
                opts.xx = true;
            } else {
                return RespValue::error("ERR syntax error");
            }
        }
        if (opts.nx && opts.xx) {
            return RespValue::error("ERR XX and NX options at the same time are not compatible");
        }
        return db_.set(args[1], args[2], opts) ? RespValue::simple_string("OK") : RespValue::null_bulk();
    };

    handlers_["GET"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("get");
        return db_.get(args[1]);
    };

    handlers_["GETRANGE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 4) return wrong_arity("getrange");
        const auto start = parse_int64_exact(args[2]);
        const auto end = parse_int64_exact(args[3]);
        if (!start || !end) return invalid_int_err();
        return db_.getrange(args[1], *start, *end);
    };

    handlers_["INCR"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("incr");
        return db_.incrby(args[1], 1);
    };

    handlers_["INCRBY"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("incrby");
        const auto delta = parse_int64_exact(args[2]);
        if (!delta) return invalid_int_err();
        return db_.incrby(args[1], *delta);
    };

    handlers_["DECR"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("decr");
        return db_.incrby(args[1], -1);
    };

    handlers_["DECRBY"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("decrby");
        const auto delta = parse_int64_exact(args[2]);
        if (!delta) return invalid_int_err();
        if (*delta == std::numeric_limits<std::int64_t>::min()) {
            return RespValue::error("ERR increment or decrement would overflow");
        }
        return db_.incrby(args[1], -(*delta));
    };

    handlers_["APPEND"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("append");
        return db_.append(args[1], args[2]);
    };

    handlers_["STRLEN"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("strlen");
        return db_.strlen(args[1]);
    };

    handlers_["MSET"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3 || (args.size() - 1) % 2 != 0) return wrong_arity("mset");
        std::vector<std::pair<std::string_view, std::string_view>> pairs;
        pairs.reserve((args.size() - 1) / 2);
        for (std::size_t i = 1; i < args.size(); i += 2) {
            pairs.emplace_back(args[i], args[i + 1]);
        }
        db_.mset(pairs);
        return RespValue::simple_string("OK");
    };

    handlers_["MGET"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 2) return wrong_arity("mget");
        return db_.mget(args.subspan(1));
    };

    // ========================================================================
    // List Commands
    // ========================================================================
    handlers_["LPUSH"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("lpush");
        return db_.lpush(args[1], args.subspan(2), false);
    };

    handlers_["RPUSH"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("rpush");
        return db_.rpush(args[1], args.subspan(2), false);
    };

    handlers_["LPUSHX"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("lpushx");
        return db_.lpush(args[1], args.subspan(2), true);
    };

    handlers_["RPUSHX"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("rpushx");
        return db_.rpush(args[1], args.subspan(2), true);
    };

    handlers_["LPOP"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() == 2) return db_.lpop(args[1]);
        if (args.size() == 3) {
            const auto cnt = parse_int64_exact(args[2]);
            if (!cnt) return invalid_int_err();
            return db_.lpop(args[1], *cnt);
        }
        return wrong_arity("lpop");
    };

    handlers_["RPOP"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() == 2) return db_.rpop(args[1]);
        if (args.size() == 3) {
            const auto cnt = parse_int64_exact(args[2]);
            if (!cnt) return invalid_int_err();
            return db_.rpop(args[1], *cnt);
        }
        return wrong_arity("rpop");
    };

    handlers_["LRANGE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 4) return wrong_arity("lrange");
        const auto start = parse_int64_exact(args[2]);
        const auto stop = parse_int64_exact(args[3]);
        if (!start || !stop) return invalid_int_err();
        return db_.lrange(args[1], *start, *stop);
    };

    handlers_["LLEN"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("llen");
        return db_.llen(args[1]);
    };

    handlers_["LSET"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 4) return wrong_arity("lset");
        const auto idx = parse_int64_exact(args[2]);
        if (!idx) return invalid_int_err();
        return db_.lset(args[1], *idx, args[3]);
    };

    handlers_["LINSERT"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 5) return wrong_arity("linsert");
        const std::string dir = to_upper(args[2]);
        if (dir != "BEFORE" && dir != "AFTER") {
            return RespValue::error("ERR syntax error");
        }
        return db_.linsert(args[1], dir == "BEFORE", args[3], args[4]);
    };

    handlers_["LINDEX"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("lindex");
        const auto idx = parse_int64_exact(args[2]);
        if (!idx) return invalid_int_err();
        return db_.lindex(args[1], *idx);
    };

    handlers_["LREM"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 4) return wrong_arity("lrem");
        const auto cnt = parse_int64_exact(args[2]);
        if (!cnt) return invalid_int_err();
        return db_.lrem(args[1], *cnt, args[3]);
    };

    handlers_["SORT"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 2) return wrong_arity("sort");
        bool desc = false;
        bool alpha = false;
        for (std::size_t i = 2; i < args.size(); ++i) {
            const std::string opt = to_upper(args[i]);
            if (opt == "DESC") desc = true;
            else if (opt == "ASC") desc = false;
            else if (opt == "ALPHA") alpha = true;
            else return RespValue::error("ERR syntax error");
        }
        return db_.sort_list(args[1], desc, alpha);
    };

    handlers_["LSORT"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("lsort");
        return db_.sort_list(args[1], false, true);
    };

    // ========================================================================
    // Hash Commands
    // ========================================================================
    handlers_["HSET"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 4 || (args.size() - 2) % 2 != 0) return wrong_arity("hset");
        std::vector<std::pair<std::string_view, std::string_view>> fvs;
        fvs.reserve((args.size() - 2) / 2);
        for (std::size_t i = 2; i < args.size(); i += 2) {
            fvs.emplace_back(args[i], args[i + 1]);
        }
        return db_.hset(args[1], fvs);
    };

    handlers_["HGET"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("hget");
        return db_.hget(args[1], args[2]);
    };

    handlers_["HGETALL"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("hgetall");
        return db_.hgetall(args[1]);
    };

    handlers_["HKEYS"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("hkeys");
        return db_.hkeys(args[1]);
    };

    handlers_["HVALS"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("hvals");
        return db_.hvals(args[1]);
    };

    handlers_["HEXISTS"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("hexists");
        return db_.hexists(args[1], args[2]);
    };

    handlers_["HLEN"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("hlen");
        return db_.hlen(args[1]);
    };

    handlers_["HSTRLEN"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("hstrlen");
        return db_.hstrlen(args[1], args[2]);
    };

    handlers_["HDEL"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("hdel");
        return db_.hdel(args[1], args.subspan(2));
    };

    // ========================================================================
    // Set Commands
    // ========================================================================
    handlers_["SADD"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("sadd");
        return db_.sadd(args[1], args.subspan(2));
    };

    handlers_["SREM"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("srem");
        return db_.srem(args[1], args.subspan(2));
    };

    handlers_["SMEMBERS"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("smembers");
        return db_.smembers(args[1]);
    };

    handlers_["SCARD"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("scard");
        return db_.scard(args[1]);
    };

    handlers_["SISMEMBER"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("sismember");
        return db_.sismember(args[1], args[2]);
    };

    handlers_["SDIFF"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 2) return wrong_arity("sdiff");
        return db_.sdiff(args.subspan(1));
    };

    handlers_["SINTER"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 2) return wrong_arity("sinter");
        return db_.sinter(args.subspan(1));
    };

    handlers_["SUNION"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 2) return wrong_arity("sunion");
        return db_.sunion(args.subspan(1));
    };

    handlers_["SPOP"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() == 2) return db_.spop(args[1]);
        if (args.size() == 3) {
            const auto cnt = parse_int64_exact(args[2]);
            if (!cnt) return invalid_int_err();
            return db_.spop(args[1], *cnt);
        }
        return wrong_arity("spop");
    };

    // ========================================================================
    // Sorted Set (ZSet) Commands
    // ========================================================================
    handlers_["ZADD"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 4 || (args.size() - 2) % 2 != 0) return wrong_arity("zadd");
        std::vector<std::pair<double, std::string_view>> sms;
        sms.reserve((args.size() - 2) / 2);
        for (std::size_t i = 2; i < args.size(); i += 2) {
            const auto sc = parse_double_exact(args[i]);
            if (!sc) {
                return RespValue::error("ERR value is not a valid float");
            }
            sms.emplace_back(*sc, args[i + 1]);
        }
        return db_.zadd(args[1], sms);
    };

    handlers_["ZRANGE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 4 && args.size() != 5) return wrong_arity("zrange");
        const auto start = parse_int64_exact(args[2]);
        const auto stop = parse_int64_exact(args[3]);
        if (!start || !stop) return invalid_int_err();
        bool with_scores = false;
        if (args.size() == 5) {
            if (to_upper(args[4]) != "WITHSCORES") {
                return RespValue::error("ERR syntax error");
            }
            with_scores = true;
        }
        return db_.zrange(args[1], *start, *stop, with_scores);
    };

    handlers_["ZCARD"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 2) return wrong_arity("zcard");
        return db_.zcard(args[1]);
    };

    handlers_["ZREM"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() < 3) return wrong_arity("zrem");
        return db_.zrem(args[1], args.subspan(2));
    };

    handlers_["ZSCORE"] = [this](std::span<const std::string> args) -> RespValue {
        if (args.size() != 3) return wrong_arity("zscore");
        return db_.zscore(args[1], args[2]);
    };
}

} // namespace mini_redis
