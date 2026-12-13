#include "redis/command_dispatcher.hpp"
#include "redis/database.hpp"
#include "redis/resp.hpp"
#include "redis/storage.hpp"
#include "redis/tcp_server.hpp"
#include "redis/types.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace mini_redis {
namespace {

class RedisFixture : public ::testing::Test {
protected:
    Database db;
    CommandDispatcher disp{db};

    RespValue run(std::initializer_list<std::string> args) {
        std::vector<std::string> vec(args);
        return disp.execute(vec);
    }

    RespValue run_vec(const std::vector<std::string>& args) {
        return disp.execute(args);
    }
};

// ============================================================================
// 1. General Commands, Glob Patterns, Case-Insensitivity & Error Handling
// ============================================================================

TEST_F(RedisFixture, EmptyAndUnknownCommands) {
    EXPECT_TRUE(disp.execute({}).is_error());
    auto r = run({"NO_SUCH_COMMAND", "arg"});
    EXPECT_TRUE(r.is_error());
    EXPECT_NE(r.as_string().find("unknown command"), std::string_view::npos);
}

TEST_F(RedisFixture, PingEchoQuitExitAndCommandHandshake) {
    auto r1 = run({"ping"});
    EXPECT_EQ(r1.type(), RespType::SimpleString);
    EXPECT_EQ(r1.as_string(), "PONG");

    auto r2 = run({"PiNg", "custom msg"});
    EXPECT_EQ(r2.type(), RespType::BulkString);
    EXPECT_EQ(r2.as_string(), "custom msg");
    EXPECT_TRUE(run({"PING", "a", "b"}).is_error());

    auto r3 = run({"eChO", "hello"});
    EXPECT_EQ(r3.type(), RespType::BulkString);
    EXPECT_EQ(r3.as_string(), "hello");
    EXPECT_TRUE(run({"ECHO"}).is_error());
    EXPECT_TRUE(run({"ECHO", "a", "b"}).is_error());

    EXPECT_EQ(run({"QUIT"}).as_string(), "OK");
    EXPECT_EQ(run({"EXIT"}).as_string(), "OK");
    EXPECT_TRUE(run({"QUIT", "extra"}).is_error());

    EXPECT_EQ(run({"COMMAND"}).type(), RespType::Array);
}

TEST_F(RedisFixture, KeysGlobPatternsAndLegacyKeysStar) {
    (void)run({"SET", "hello", "1"});
    (void)run({"SET", "hallo", "2"});
    (void)run({"SET", "hxllo", "3"});
    (void)run({"SET", "heeeello", "4"});
    (void)run({"SET", "hillo", "5"});
    (void)run({"SET", "user:10", "6"});

    // '?' single character
    auto q = run({"KEYS", "h?llo"});
    ASSERT_EQ(q.as_array().size(), 4u);

    // '*' wildcard
    auto s = run({"KEYS", "h*llo"});
    ASSERT_EQ(s.as_array().size(), 5u);

    // Character class [ae]
    auto cc = run({"KEYS", "h[ae]llo"});
    ASSERT_EQ(cc.as_array().size(), 2u);
    EXPECT_EQ(cc.as_array()[0].as_string(), "hallo");
    EXPECT_EQ(cc.as_array()[1].as_string(), "hello");

    // Negated character class [^e]
    auto ncc = run({"KEYS", "h[^e]llo"});
    ASSERT_EQ(ncc.as_array().size(), 3u);

    // Range character class [a-f]
    auto rcc = run({"KEYS", "h[a-f]llo"});
    ASSERT_EQ(rcc.as_array().size(), 2u);

    // Legacy KEYS* alias
    EXPECT_EQ(run({"KEYS*"}).as_array().size(), 6u);
    EXPECT_TRUE(run({"KEYS"}).is_error());
    EXPECT_TRUE(run({"KEYS*", "extra"}).is_error());
}

TEST_F(RedisFixture, TypeExistsDelDbsizeFlushallAcrossAllFiveTypes) {
    (void)run({"SET", "k:str", "v"});
    (void)run({"LPUSH", "k:list", "a"});
    (void)run({"HSET", "k:hash", "f", "v"});
    (void)run({"SADD", "k:set", "m"});
    (void)run({"ZADD", "k:zset", "1.5", "m"});

    EXPECT_EQ(run({"DBSIZE"}).as_integer(), 5);
    EXPECT_EQ(run({"TYPE", "k:str"}).as_string(), "string");
    EXPECT_EQ(run({"TYPE", "k:list"}).as_string(), "list");
    EXPECT_EQ(run({"TYPE", "k:hash"}).as_string(), "hash");
    EXPECT_EQ(run({"TYPE", "k:set"}).as_string(), "set");
    EXPECT_EQ(run({"TYPE", "k:zset"}).as_string(), "zset");
    EXPECT_EQ(run({"TYPE", "missing"}).as_string(), "none");

    // Repeated keys in EXISTS count each occurrence per Redis semantics
    EXPECT_EQ(run({"EXISTS", "k:str", "k:list", "k:hash", "k:set", "k:zset", "missing"}).as_integer(), 5);
    EXPECT_EQ(run({"EXISTS", "k:str", "k:str"}).as_integer(), 2);

    // DEL deletes multiple types and ignores duplicates/missing
    EXPECT_EQ(run({"DEL", "k:str", "k:str", "k:hash", "missing"}).as_integer(), 2);
    EXPECT_EQ(run({"DBSIZE"}).as_integer(), 3);

    EXPECT_EQ(run({"FLUSHALL"}).as_string(), "OK");
    EXPECT_EQ(run({"DBSIZE"}).as_integer(), 0);

    // Arity checks
    EXPECT_TRUE(run({"EXISTS"}).is_error());
    EXPECT_TRUE(run({"DEL"}).is_error());
    EXPECT_TRUE(run({"TYPE"}).is_error());
    EXPECT_TRUE(run({"DBSIZE", "x"}).is_error());
    EXPECT_TRUE(run({"FLUSHALL", "x"}).is_error());
}

TEST_F(RedisFixture, WrongTypeMatrixAcrossAllFiveTypes) {
    (void)run({"SET", "s", "hello"});
    (void)run({"RPUSH", "l", "a"});
    (void)run({"HSET", "h", "f", "v"});
    (void)run({"SADD", "st", "m"});
    (void)run({"ZADD", "z", "1", "m"});

    // String key rejects List, Hash, Set, ZSet ops
    EXPECT_TRUE(run({"LPUSH", "s", "x"}).is_error());
    EXPECT_TRUE(run({"RPUSH", "s", "x"}).is_error());
    EXPECT_TRUE(run({"LPOP", "s"}).is_error());
    EXPECT_TRUE(run({"LRANGE", "s", "0", "-1"}).is_error());
    EXPECT_TRUE(run({"HSET", "s", "f", "v"}).is_error());
    EXPECT_TRUE(run({"HGET", "s", "f"}).is_error());
    EXPECT_TRUE(run({"SADD", "s", "m"}).is_error());
    EXPECT_TRUE(run({"SMEMBERS", "s"}).is_error());
    EXPECT_TRUE(run({"ZADD", "s", "1", "m"}).is_error());
    EXPECT_TRUE(run({"ZRANGE", "s", "0", "-1"}).is_error());

    // Non-string keys reject String ops
    for (const char* k : {"l", "h", "st", "z"}) {
        EXPECT_TRUE(run_vec({"GET", k}).is_error());
        EXPECT_TRUE(run_vec({"GETRANGE", k, "0", "1"}).is_error());
        EXPECT_TRUE(run_vec({"INCR", k}).is_error());
        EXPECT_TRUE(run_vec({"APPEND", k, "x"}).is_error());
        EXPECT_TRUE(run_vec({"STRLEN", k}).is_error());
    }

    // SET overwrites any existing type cleanly
    EXPECT_EQ(run({"SET", "l", "now_a_string"}).as_string(), "OK");
    EXPECT_EQ(run({"TYPE", "l"}).as_string(), "string");
    EXPECT_EQ(run({"GET", "l"}).as_string(), "now_a_string");
}

// ============================================================================
// 2. String Commands & Edge Cases
// ============================================================================

TEST_F(RedisFixture, StringSetGetEmptyAndBinaryPayloads) {
    // Empty value
    EXPECT_EQ(run({"SET", "empty", ""}).as_string(), "OK");
    auto r_empty = run({"GET", "empty"});
    EXPECT_EQ(r_empty.type(), RespType::BulkString);
    EXPECT_EQ(r_empty.as_string(), "");
    EXPECT_EQ(run({"STRLEN", "empty"}).as_integer(), 0);

    // Binary value with embedded null bytes and CRLF
    std::string bin("abc\0def\r\nghi", 12);
    EXPECT_EQ(run_vec({"SET", "bin", bin}).as_string(), "OK");
    auto r_bin = run({"GET", "bin"});
    EXPECT_EQ(r_bin.as_string(), bin);
    EXPECT_EQ(run({"STRLEN", "bin"}).as_integer(), 12);

    // Missing key
    EXPECT_TRUE(run({"GET", "does_not_exist"}).is_null());
    EXPECT_EQ(run({"STRLEN", "does_not_exist"}).as_integer(), 0);
}

TEST_F(RedisFixture, StringSetOptionsNxXxExPxAndErrors) {
    EXPECT_EQ(run({"SET", "k", "v1", "NX"}).as_string(), "OK");
    EXPECT_TRUE(run({"SET", "k", "v2", "NX"}).is_null());
    EXPECT_EQ(run({"GET", "k"}).as_string(), "v1");

    EXPECT_EQ(run({"SET", "k", "v2", "XX"}).as_string(), "OK");
    EXPECT_EQ(run({"GET", "k"}).as_string(), "v2");
    EXPECT_TRUE(run({"SET", "missing", "v", "XX"}).is_null());

    // Invalid option combinations & bad expire times
    EXPECT_TRUE(run({"SET", "k", "v", "NX", "XX"}).is_error());
    EXPECT_TRUE(run({"SET", "k", "v", "EX", "0"}).is_error());
    EXPECT_TRUE(run({"SET", "k", "v", "EX", "-5"}).is_error());
    EXPECT_TRUE(run({"SET", "k", "v", "PX", "0"}).is_error());
    EXPECT_TRUE(run({"SET", "k", "v", "PX", "notanint"}).is_error());
    EXPECT_TRUE(run({"SET", "k", "v", "EX", "10", "PX", "100"}).is_error());
    EXPECT_TRUE(run({"SET", "k", "v", "EX"}).is_error());
    EXPECT_TRUE(run({"SET", "k", "v", "BADOPT"}).is_error());

    // Overwriting a key with SET without EX/PX clears any previous TTL
    EXPECT_EQ(run({"SET", "k", "v3", "EX", "100"}).as_string(), "OK");
    EXPECT_GT(run({"TTL", "k"}).as_integer(), 0);
    EXPECT_EQ(run({"SET", "k", "v4"}).as_string(), "OK");
    EXPECT_EQ(run({"TTL", "k"}).as_integer(), -1);
}

TEST_F(RedisFixture, StringGetRangeAppendMsetMget) {
    (void)run({"SET", "s", "Hello, Redis!"});
    EXPECT_EQ(run({"GETRANGE", "s", "0", "4"}).as_string(), "Hello");
    EXPECT_EQ(run({"GETRANGE", "s", "-6", "-1"}).as_string(), "Redis!");
    EXPECT_EQ(run({"GETRANGE", "s", "-100", "4"}).as_string(), "Hello");
    EXPECT_EQ(run({"GETRANGE", "s", "7", "100"}).as_string(), "Redis!");
    EXPECT_EQ(run({"GETRANGE", "s", "5", "2"}).as_string(), "");
    EXPECT_EQ(run({"GETRANGE", "s", "-100", "-50"}).as_string(), "");
    EXPECT_EQ(run({"GETRANGE", "missing", "0", "5"}).as_string(), "");
    EXPECT_TRUE(run({"GETRANGE", "s", "abc", "5"}).is_error());

    // APPEND creates key if missing, appends if present
    EXPECT_EQ(run({"APPEND", "newstr", "foo"}).as_integer(), 3);
    EXPECT_EQ(run({"APPEND", "newstr", "bar"}).as_integer(), 6);
    EXPECT_EQ(run({"GET", "newstr"}).as_string(), "foobar");

    // MSET / MGET (MGET returns nil for missing AND non-string keys, per Redis spec)
    EXPECT_EQ(run({"MSET", "a", "1", "b", "2"}).as_string(), "OK");
    (void)run({"LPUSH", "alist", "item"});
    auto mg = run({"MGET", "a", "missing", "alist", "b"});
    ASSERT_EQ(mg.as_array().size(), 4u);
    EXPECT_EQ(mg.as_array()[0].as_string(), "1");
    EXPECT_TRUE(mg.as_array()[1].is_null());
    EXPECT_TRUE(mg.as_array()[2].is_null());
    EXPECT_EQ(mg.as_array()[3].as_string(), "2");

    EXPECT_TRUE(run({"MSET", "onlykey"}).is_error());
    EXPECT_TRUE(run({"MSET", "k1", "v1", "k2"}).is_error());
    EXPECT_TRUE(run({"MGET"}).is_error());
}

TEST_F(RedisFixture, IncrDecrIncrByDecrByOverflowUnderflowAndTtlPreservation) {
    EXPECT_EQ(run({"INCR", "c"}).as_integer(), 1);
    EXPECT_EQ(run({"DECR", "c"}).as_integer(), 0);
    EXPECT_EQ(run({"DECR", "c"}).as_integer(), -1);
    EXPECT_EQ(run({"INCRBY", "c", "25"}).as_integer(), 24);
    EXPECT_EQ(run({"DECRBY", "c", "10"}).as_integer(), 14);
    EXPECT_EQ(run({"INCRBY", "c", "-4"}).as_integer(), 10);

    // INCR preserves existing TTL on key
    EXPECT_EQ(run({"EXPIRE", "c", "120"}).as_integer(), 1);
    EXPECT_EQ(run({"INCR", "c"}).as_integer(), 11);
    EXPECT_GT(run({"TTL", "c"}).as_integer(), 60);

    // 64-bit signed overflow & underflow protection
    (void)run({"SET", "max64", "9223372036854775807"});
    EXPECT_TRUE(run({"INCR", "max64"}).is_error());
    EXPECT_TRUE(run({"INCRBY", "max64", "1"}).is_error());

    (void)run({"SET", "min64", "-9223372036854775808"});
    EXPECT_TRUE(run({"DECR", "min64"}).is_error());
    EXPECT_TRUE(run({"DECRBY", "min64", "1"}).is_error());
    EXPECT_TRUE(run({"DECRBY", "c", "-9223372036854775808"}).is_error());

    // Non-numeric string
    (void)run({"SET", "text", "12.5"});
    EXPECT_TRUE(run({"INCR", "text"}).is_error());
    EXPECT_TRUE(run({"INCRBY", "c", "xyz"}).is_error());
}

// ============================================================================
// 3. List Commands & Edge Cases
// ============================================================================

TEST_F(RedisFixture, ListPushOrderPushxPopAndAutoDeleteEmptyKey) {
    // LPUSHX / RPUSHX do nothing on non-existent keys
    EXPECT_EQ(run({"LPUSHX", "lst", "a"}).as_integer(), 0);
    EXPECT_EQ(run({"RPUSHX", "lst", "a"}).as_integer(), 0);
    EXPECT_EQ(run({"EXISTS", "lst"}).as_integer(), 0);

    // LPUSH k a b c pushes a, then b, then c to head -> [c, b, a]
    EXPECT_EQ(run({"LPUSH", "lst", "a", "b", "c"}).as_integer(), 3);
    auto lr = run({"LRANGE", "lst", "0", "-1"});
    ASSERT_EQ(lr.as_array().size(), 3u);
    EXPECT_EQ(lr.as_array()[0].as_string(), "c");
    EXPECT_EQ(lr.as_array()[1].as_string(), "b");
    EXPECT_EQ(lr.as_array()[2].as_string(), "a");

    EXPECT_EQ(run({"LPUSHX", "lst", "head"}).as_integer(), 4);
    EXPECT_EQ(run({"RPUSHX", "lst", "tail"}).as_integer(), 5);
    EXPECT_EQ(run({"LLEN", "lst"}).as_integer(), 5);

    // LPOP / RPOP with count 0 returns empty array and keeps list intact
    EXPECT_EQ(run({"LPOP", "lst", "0"}).as_array().size(), 0u);
    EXPECT_EQ(run({"RPOP", "lst", "0"}).as_array().size(), 0u);
    EXPECT_TRUE(run({"LPOP", "lst", "-1"}).is_error());
    EXPECT_TRUE(run({"RPOP", "lst", "-1"}).is_error());
    EXPECT_EQ(run({"LLEN", "lst"}).as_integer(), 5);

    // Single pop
    EXPECT_EQ(run({"LPOP", "lst"}).as_string(), "head");
    EXPECT_EQ(run({"RPOP", "lst"}).as_string(), "tail");

    // Multi pop larger than list empties and deletes key automatically
    auto popped = run({"RPOP", "lst", "10"});
    ASSERT_EQ(popped.as_array().size(), 3u);
    EXPECT_EQ(popped.as_array()[0].as_string(), "a");
    EXPECT_EQ(popped.as_array()[2].as_string(), "c");
    EXPECT_EQ(run({"EXISTS", "lst"}).as_integer(), 0);
    EXPECT_TRUE(run({"LPOP", "lst"}).is_null());
}

TEST_F(RedisFixture, ListIndexSetInsertRemAndRangeClamping) {
    (void)run({"RPUSH", "l", "a", "b", "c", "b", "d", "b"});

    // LRANGE clamping
    EXPECT_EQ(run({"LRANGE", "l", "-100", "-50"}).as_array().size(), 0u);
    EXPECT_EQ(run({"LRANGE", "l", "4", "2"}).as_array().size(), 0u);
    EXPECT_EQ(run({"LRANGE", "l", "-2", "-1"}).as_array().size(), 2u);

    // LINDEX
    EXPECT_EQ(run({"LINDEX", "l", "0"}).as_string(), "a");
    EXPECT_EQ(run({"LINDEX", "l", "-1"}).as_string(), "b");
    EXPECT_TRUE(run({"LINDEX", "l", "99"}).is_null());
    EXPECT_TRUE(run({"LINDEX", "l", "-99"}).is_null());
    EXPECT_TRUE(run({"LINDEX", "missing", "0"}).is_null());

    // LSET
    EXPECT_EQ(run({"LSET", "l", "0", "A"}).as_string(), "OK");
    EXPECT_EQ(run({"LSET", "l", "-1", "B_LAST"}).as_string(), "OK");
    EXPECT_TRUE(run({"LSET", "l", "50", "x"}).is_error());
    EXPECT_TRUE(run({"LSET", "missing", "0", "x"}).is_error());

    // LINSERT BEFORE / AFTER (case-insensitive)
    EXPECT_EQ(run({"LINSERT", "l", "before", "b", "pre_b"}).as_integer(), 7);
    EXPECT_EQ(run({"LINSERT", "l", "after", "b", "post_b"}).as_integer(), 8);
    EXPECT_EQ(run({"LINSERT", "l", "BEFORE", "missing_pivot", "x"}).as_integer(), -1);
    EXPECT_EQ(run({"LINSERT", "missing_key", "BEFORE", "b", "x"}).as_integer(), 0);
    EXPECT_TRUE(run({"LINSERT", "l", "MIDDLE", "b", "x"}).is_error());

    // LREM count > 0, count < 0, count == 0, and INT64_MIN edge case
    (void)run({"RPUSH", "r", "x", "1", "x", "2", "x", "3", "x"});
    EXPECT_EQ(run({"LREM", "r", "1", "x"}).as_integer(), 1);
    EXPECT_EQ(run({"LREM", "r", "-1", "x"}).as_integer(), 1);
    EXPECT_EQ(run({"LREM", "r", "0", "x"}).as_integer(), 2);
    EXPECT_EQ(run({"LLEN", "r"}).as_integer(), 3);
    EXPECT_EQ(run({"LREM", "r", "-9223372036854775808", "1"}).as_integer(), 1);
    EXPECT_EQ(run({"LREM", "missing", "0", "x"}).as_integer(), 0);
}

TEST_F(RedisFixture, ListAndSetSortNumericAlphaAscDescAndErrors) {
    (void)run({"RPUSH", "nums", "10", "2.5", "-3", "100", "2"});
    auto asc = run({"SORT", "nums"});
    ASSERT_EQ(asc.as_array().size(), 5u);
    EXPECT_EQ(asc.as_array()[0].as_string(), "-3");
    EXPECT_EQ(asc.as_array()[1].as_string(), "2");
    EXPECT_EQ(asc.as_array()[2].as_string(), "2.5");
    EXPECT_EQ(asc.as_array()[4].as_string(), "100");

    auto desc = run({"SORT", "nums", "DESC"});
    EXPECT_EQ(desc.as_array()[0].as_string(), "100");
    EXPECT_EQ(desc.as_array()[4].as_string(), "-3");

    auto alpha_desc = run({"SORT", "nums", "ALPHA", "DESC"});
    EXPECT_EQ(alpha_desc.as_array()[0].as_string(), "2.5");

    // Non-numeric elements fail numeric SORT, succeed with ALPHA / LSORT
    (void)run({"RPUSH", "words", "banana", "apple", "cherry"});
    EXPECT_TRUE(run({"SORT", "words"}).is_error());
    auto sorted_words = run({"LSORT", "words"});
    ASSERT_EQ(sorted_words.as_array().size(), 3u);
    EXPECT_EQ(sorted_words.as_array()[0].as_string(), "apple");
    EXPECT_EQ(sorted_words.as_array()[2].as_string(), "cherry");

    // SORT works on Sets too, rejects Strings, returns empty on missing
    (void)run({"SADD", "numset", "30", "5", "12"});
    auto ssort = run({"SORT", "numset", "ASC"});
    ASSERT_EQ(ssort.as_array().size(), 3u);
    EXPECT_EQ(ssort.as_array()[0].as_string(), "5");
    EXPECT_EQ(run({"SORT", "missing"}).as_array().size(), 0u);
    EXPECT_TRUE(run({"SORT", "nums", "INVALID"}).is_error());
}

// ============================================================================
// 4. Hash Commands & Edge Cases
// ============================================================================

TEST_F(RedisFixture, HashAllCommandsMissingAndAutoDelete) {
    EXPECT_EQ(run({"HSET", "h", "name", "Ashot", "lang", "C++20"}).as_integer(), 2);
    EXPECT_EQ(run({"HSET", "h", "lang", "C++20/STL", "city", "Yerevan"}).as_integer(), 1);

    EXPECT_EQ(run({"HGET", "h", "name"}).as_string(), "Ashot");
    EXPECT_EQ(run({"HGET", "h", "lang"}).as_string(), "C++20/STL");
    EXPECT_TRUE(run({"HGET", "h", "missing"}).is_null());
    EXPECT_TRUE(run({"HGET", "missing_key", "f"}).is_null());

    EXPECT_EQ(run({"HEXISTS", "h", "city"}).as_integer(), 1);
    EXPECT_EQ(run({"HEXISTS", "h", "none"}).as_integer(), 0);
    EXPECT_EQ(run({"HEXISTS", "missing_key", "f"}).as_integer(), 0);

    EXPECT_EQ(run({"HLEN", "h"}).as_integer(), 3);
    EXPECT_EQ(run({"HLEN", "missing_key"}).as_integer(), 0);
    EXPECT_EQ(run({"HSTRLEN", "h", "name"}).as_integer(), 5);
    EXPECT_EQ(run({"HSTRLEN", "h", "missing"}).as_integer(), 0);

    // Deterministic sorted HKEYS / HVALS / HGETALL
    auto hk = run({"HKEYS", "h"});
    ASSERT_EQ(hk.as_array().size(), 3u);
    EXPECT_EQ(hk.as_array()[0].as_string(), "city");
    EXPECT_EQ(hk.as_array()[1].as_string(), "lang");
    EXPECT_EQ(hk.as_array()[2].as_string(), "name");

    auto hv = run({"HVALS", "h"});
    ASSERT_EQ(hv.as_array().size(), 3u);
    EXPECT_EQ(hv.as_array()[0].as_string(), "Yerevan");

    auto hall = run({"HGETALL", "h"});
    ASSERT_EQ(hall.as_array().size(), 6u);
    EXPECT_EQ(hall.as_array()[0].as_string(), "city");
    EXPECT_EQ(hall.as_array()[1].as_string(), "Yerevan");

    // Odd field-value args error
    EXPECT_TRUE(run({"HSET", "h", "only_field"}).is_error());
    EXPECT_TRUE(run({"HDEL", "h"}).is_error());

    // Removing all fields deletes the hash key
    EXPECT_EQ(run({"HDEL", "h", "name", "lang", "city", "ghost"}).as_integer(), 3);
    EXPECT_EQ(run({"EXISTS", "h"}).as_integer(), 0);
    EXPECT_EQ(run({"HDEL", "missing_key", "f"}).as_integer(), 0);
}

// ============================================================================
// 5. Set Commands & Set Algebra
// ============================================================================

TEST_F(RedisFixture, SetAllCommandsAlgebraAndSpopEdgeCases) {
    EXPECT_EQ(run({"SADD", "s1", "a", "b", "c", "a"}).as_integer(), 3);
    EXPECT_EQ(run({"SADD", "s2", "b", "c", "d"}).as_integer(), 3);
    EXPECT_EQ(run({"SADD", "s3", "c", "e"}).as_integer(), 2);

    EXPECT_EQ(run({"SCARD", "s1"}).as_integer(), 3);
    EXPECT_EQ(run({"SCARD", "missing"}).as_integer(), 0);
    EXPECT_EQ(run({"SISMEMBER", "s1", "b"}).as_integer(), 1);
    EXPECT_EQ(run({"SISMEMBER", "s1", "z"}).as_integer(), 0);
    EXPECT_EQ(run({"SMEMBERS", "s1"}).as_array().size(), 3u);

    // 3-set SDIFF, SINTER, SUNION
    auto diff = run({"SDIFF", "s1", "s2", "s3"});
    ASSERT_EQ(diff.as_array().size(), 1u);
    EXPECT_EQ(diff.as_array()[0].as_string(), "a");

    auto inter = run({"SINTER", "s1", "s2", "s3"});
    ASSERT_EQ(inter.as_array().size(), 1u);
    EXPECT_EQ(inter.as_array()[0].as_string(), "c");

    // SINTER with a missing key returns empty
    EXPECT_EQ(run({"SINTER", "s1", "missing"}).as_array().size(), 0u);

    auto uni = run({"SUNION", "s1", "s2", "s3", "missing"});
    ASSERT_EQ(uni.as_array().size(), 5u);

    // WRONGTYPE in set algebra
    (void)run({"SET", "notaset", "x"});
    EXPECT_TRUE(run({"SDIFF", "s1", "notaset"}).is_error());
    EXPECT_TRUE(run({"SINTER", "s1", "notaset"}).is_error());
    EXPECT_TRUE(run({"SUNION", "s1", "notaset"}).is_error());

    // SPOP single, count, count > card, count < 0, missing key
    EXPECT_TRUE(run({"SPOP", "missing"}).is_null());
    EXPECT_EQ(run({"SPOP", "missing", "3"}).as_array().size(), 0u);
    EXPECT_TRUE(run({"SPOP", "s1", "-1"}).is_error());

    auto popped1 = run({"SPOP", "s1"});
    EXPECT_EQ(popped1.type(), RespType::BulkString);
    EXPECT_EQ(run({"SCARD", "s1"}).as_integer(), 2);

    auto popped_rest = run({"SPOP", "s1", "10"});
    EXPECT_EQ(popped_rest.as_array().size(), 2u);
    EXPECT_EQ(run({"EXISTS", "s1"}).as_integer(), 0);

    // SREM auto-deletes empty set
    EXPECT_EQ(run({"SREM", "s3", "c", "e", "nope"}).as_integer(), 2);
    EXPECT_EQ(run({"EXISTS", "s3"}).as_integer(), 0);
}

// ============================================================================
// 6. Sorted Set (ZSet) Commands & Tie-Breaking
// ============================================================================

TEST_F(RedisFixture, ZSetOrderingTieBreakingUpdatesErrorsAndAutoDelete) {
    // Same score ties must order lexicographically by member name (official Redis rule)
    EXPECT_EQ(run({"ZADD", "lb", "100", "charlie", "100", "alice", "100", "bob"}).as_integer(), 3);
    auto tied = run({"ZRANGE", "lb", "0", "-1"});
    ASSERT_EQ(tied.as_array().size(), 3u);
    EXPECT_EQ(tied.as_array()[0].as_string(), "alice");
    EXPECT_EQ(tied.as_array()[1].as_string(), "bob");
    EXPECT_EQ(tied.as_array()[2].as_string(), "charlie");

    // Update score returns 0 newly added, moves member in sorted order
    EXPECT_EQ(run({"ZADD", "lb", "50.25", "charlie", "250", "alice"}).as_integer(), 0);
    EXPECT_EQ(run({"ZSCORE", "lb", "charlie"}).as_string(), "50.25");
    EXPECT_TRUE(run({"ZSCORE", "lb", "ghost"}).is_null());
    EXPECT_TRUE(run({"ZSCORE", "missing", "alice"}).is_null());

    auto ws = run({"ZRANGE", "lb", "0", "-1", "withscores"});
    ASSERT_EQ(ws.as_array().size(), 6u);
    EXPECT_EQ(ws.as_array()[0].as_string(), "charlie");
    EXPECT_EQ(ws.as_array()[1].as_string(), "50.25");
    EXPECT_EQ(ws.as_array()[2].as_string(), "bob");
    EXPECT_EQ(ws.as_array()[3].as_string(), "100");
    EXPECT_EQ(ws.as_array()[4].as_string(), "alice");
    EXPECT_EQ(ws.as_array()[5].as_string(), "250");

    // Negative ranges & syntax/float errors
    EXPECT_EQ(run({"ZRANGE", "lb", "-1", "-1"}).as_array()[0].as_string(), "alice");
    EXPECT_EQ(run({"ZRANGE", "lb", "-100", "-50"}).as_array().size(), 0u);
    EXPECT_TRUE(run({"ZADD", "lb", "not_a_float", "x"}).is_error());
    EXPECT_TRUE(run({"ZADD", "lb", "nan", "x"}).is_error());
    EXPECT_TRUE(run({"ZADD", "lb", "10"}).is_error());
    EXPECT_TRUE(run({"ZRANGE", "lb", "0", "-1", "BADOPT"}).is_error());

    // ZREM auto-deletes empty ZSet
    EXPECT_EQ(run({"ZREM", "lb", "alice", "bob", "charlie", "missing"}).as_integer(), 3);
    EXPECT_EQ(run({"ZCARD", "lb"}).as_integer(), 0);
    EXPECT_EQ(run({"EXISTS", "lb"}).as_integer(), 0);
}

// ============================================================================
// 7. TTL / Key Expiration Across All Types + Active jthread Reaper
// ============================================================================

TEST_F(RedisFixture, TtlExpirePexpirePersistZeroNegativeAndAllDataTypes) {
    (void)run({"SET", "s", "v"});
    (void)run({"RPUSH", "l", "a"});
    (void)run({"HSET", "h", "f", "v"});
    (void)run({"SADD", "st", "m"});
    (void)run({"ZADD", "z", "1", "m"});

    EXPECT_EQ(run({"TTL", "s"}).as_integer(), -1);
    EXPECT_EQ(run({"PTTL", "s"}).as_integer(), -1);
    EXPECT_EQ(run({"TTL", "missing"}).as_integer(), -2);
    EXPECT_EQ(run({"PTTL", "missing"}).as_integer(), -2);
    EXPECT_EQ(run({"EXPIRE", "missing", "10"}).as_integer(), 0);
    EXPECT_EQ(run({"PERSIST", "s"}).as_integer(), 0);

    // Non-positive EXPIRE / PEXPIRE deletes the key immediately
    EXPECT_EQ(run({"EXPIRE", "l", "0"}).as_integer(), 1);
    EXPECT_EQ(run({"EXISTS", "l"}).as_integer(), 0);
    EXPECT_EQ(run({"PEXPIRE", "h", "-50"}).as_integer(), 1);
    EXPECT_EQ(run({"EXISTS", "h"}).as_integer(), 0);

    // Positive TTL + PERSIST
    EXPECT_EQ(run({"EXPIRE", "s", "60"}).as_integer(), 1);
    EXPECT_GT(run({"PTTL", "s"}).as_integer(), 50000);
    EXPECT_EQ(run({"PERSIST", "s"}).as_integer(), 1);
    EXPECT_EQ(run({"TTL", "s"}).as_integer(), -1);

    // Expiration works on Sets and ZSets too
    EXPECT_EQ(run({"PEXPIRE", "st", "60"}).as_integer(), 1);
    EXPECT_EQ(run({"PEXPIRE", "z", "60"}).as_integer(), 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(110));
    EXPECT_EQ(run({"SCARD", "st"}).as_integer(), 0);
    EXPECT_EQ(run({"ZCARD", "z"}).as_integer(), 0);
    EXPECT_EQ(run({"TTL", "st"}).as_integer(), -2);

    // Background std::jthread reaper automatically cleans up expired keys without manual access
    (void)run({"SET", "bg_reap", "bye", "PX", "40"});
    std::this_thread::sleep_for(std::chrono::milliseconds(380));
    EXPECT_EQ(db.purge_expired(), 0u); // Already reaped by background jthread
    EXPECT_EQ(run({"EXISTS", "bg_reap"}).as_integer(), 0);
}

// ============================================================================
// 8. Real SQLite3 WAL Persistence Across Restarts (All Types, Binary, Deletes, Overwrites)
// ============================================================================

struct TempDbGuard {
    std::string path;
    explicit TempDbGuard(std::string_view prefix) {
        auto p = std::filesystem::temp_directory_path() /
                 (std::string{prefix} + "_" + std::to_string(Database::now_ms().count()) + ".db");
        path = p.string();
    }
    ~TempDbGuard() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path + "-wal", ec);
        std::filesystem::remove(path + "-shm", ec);
    }
};

TEST(SqlitePersistenceTest, FullReloadAllTypesBinaryBlobsMutationsAndTypeOverwrites) {
    TempDbGuard tmp("mini_redis_full");
    const std::string binary_val("bin\0data\r\n\x01\x7f", 12);

    // Session 1: write all 5 types, binary values, mutations, deletes, type overwrite, and TTLs
    {
        Database db1(std::make_unique<SqliteStorage>(tmp.path));
        CommandDispatcher d1(db1);

        (void)d1.execute(std::vector<std::string>{"SET", "str", "hello"});
        (void)d1.execute(std::vector<std::string>{"SET", "bin", binary_val});
        (void)d1.execute(std::vector<std::string>{"SET", "ttl_alive", "yes", "EX", "300"});
        (void)d1.execute(std::vector<std::string>{"SET", "ttl_dead", "no", "PX", "40"});
        (void)d1.execute(std::vector<std::string>{"SET", "persisted", "forever", "EX", "300"});
        (void)d1.execute(std::vector<std::string>{"PERSIST", "persisted"});
        (void)d1.execute(std::vector<std::string>{"SET", "deleted_key", "gone"});
        (void)d1.execute(std::vector<std::string>{"DEL", "deleted_key"});

        // Overwrite a List key with a String key
        (void)d1.execute(std::vector<std::string>{"RPUSH", "morphed", "x", "y"});
        (void)d1.execute(std::vector<std::string>{"SET", "morphed", "now_string"});

        (void)d1.execute(std::vector<std::string>{"RPUSH", "lst", "one", "two", "three"});
        (void)d1.execute(std::vector<std::string>{"LPOP", "lst"}); // leaves ["two", "three"]

        (void)d1.execute(std::vector<std::string>{"HSET", "h", "f1", "v1", "f2", "v2", "f3", "v3"});
        (void)d1.execute(std::vector<std::string>{"HDEL", "h", "f2"});

        (void)d1.execute(std::vector<std::string>{"SADD", "s", "r", "g", "b"});
        (void)d1.execute(std::vector<std::string>{"SREM", "s", "g"});

        (void)d1.execute(std::vector<std::string>{"ZADD", "z", "10", "p1", "25.5", "p2", "5", "p3"});
        (void)d1.execute(std::vector<std::string>{"ZREM", "z", "p3"});
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    // Session 2: verify exact restored state
    {
        Database db2(std::make_unique<SqliteStorage>(tmp.path));
        CommandDispatcher d2(db2);

        EXPECT_EQ(d2.execute(std::vector<std::string>{"GET", "str"}).as_string(), "hello");
        EXPECT_EQ(d2.execute(std::vector<std::string>{"GET", "bin"}).as_string(), binary_val);
        EXPECT_EQ(d2.execute(std::vector<std::string>{"GET", "ttl_alive"}).as_string(), "yes");
        EXPECT_GT(d2.execute(std::vector<std::string>{"TTL", "ttl_alive"}).as_integer(), 200);
        EXPECT_TRUE(d2.execute(std::vector<std::string>{"GET", "ttl_dead"}).is_null());
        EXPECT_EQ(d2.execute(std::vector<std::string>{"TTL", "persisted"}).as_integer(), -1);
        EXPECT_TRUE(d2.execute(std::vector<std::string>{"GET", "deleted_key"}).is_null());

        EXPECT_EQ(d2.execute(std::vector<std::string>{"TYPE", "morphed"}).as_string(), "string");
        EXPECT_EQ(d2.execute(std::vector<std::string>{"GET", "morphed"}).as_string(), "now_string");

        auto l = d2.execute(std::vector<std::string>{"LRANGE", "lst", "0", "-1"});
        ASSERT_EQ(l.as_array().size(), 2u);
        EXPECT_EQ(l.as_array()[0].as_string(), "two");
        EXPECT_EQ(l.as_array()[1].as_string(), "three");

        EXPECT_EQ(d2.execute(std::vector<std::string>{"HLEN", "h"}).as_integer(), 2);
        EXPECT_TRUE(d2.execute(std::vector<std::string>{"HGET", "h", "f2"}).is_null());
        EXPECT_EQ(d2.execute(std::vector<std::string>{"HGET", "h", "f3"}).as_string(), "v3");

        EXPECT_EQ(d2.execute(std::vector<std::string>{"SCARD", "s"}).as_integer(), 2);
        EXPECT_EQ(d2.execute(std::vector<std::string>{"SISMEMBER", "s", "g"}).as_integer(), 0);

        auto z = d2.execute(std::vector<std::string>{"ZRANGE", "z", "0", "-1", "WITHSCORES"});
        ASSERT_EQ(z.as_array().size(), 4u);
        EXPECT_EQ(z.as_array()[0].as_string(), "p1");
        EXPECT_EQ(z.as_array()[3].as_string(), "25.5");

        // Verify FLUSHALL clears SQLite on disk too
        (void)d2.execute(std::vector<std::string>{"FLUSHALL"});
    }

    // Session 3: verify DB is completely empty after FLUSHALL restart
    {
        Database db3(std::make_unique<SqliteStorage>(tmp.path));
        EXPECT_EQ(db3.dbsize(), 0);
    }
}

// ============================================================================
// 9. RESP2 & Inline Protocol Framing, Pipelining, Byte-by-Byte Fragmentation & Large Payloads
// ============================================================================

TEST(RespProtocolTest, AllSevenRespTypesNestedArraysAndHumanFormatting) {
    std::vector<RespValue> nested;
    nested.push_back(RespValue::simple_string("OK"));
    nested.push_back(RespValue::error("ERR boom"));
    nested.push_back(RespValue::integer_val(-9876543210LL));
    nested.push_back(RespValue::bulk_string(std::string("a\0b\r\nc", 6)));
    nested.push_back(RespValue::null_bulk());
    nested.push_back(RespValue::null_array());
    std::vector<RespValue> inner;
    inner.push_back(RespValue::bulk_string("inner_val"));
    nested.push_back(RespValue::array_val(std::move(inner)));

    RespValue root = RespValue::array_val(std::move(nested));
    std::string wire = serialize_resp(root);

    RespValue decoded;
    std::string err;
    EXPECT_EQ(parse_resp_value(wire, decoded, err), ParseStatus::Ok);
    EXPECT_TRUE(wire.empty());
    ASSERT_EQ(decoded.type(), RespType::Array);
    ASSERT_EQ(decoded.as_array().size(), 7u);
    EXPECT_EQ(decoded.as_array()[0].as_string(), "OK");
    EXPECT_EQ(decoded.as_array()[1].as_string(), "ERR boom");
    EXPECT_EQ(decoded.as_array()[2].as_integer(), -9876543210LL);
    EXPECT_EQ(decoded.as_array()[3].as_string(), std::string_view("a\0b\r\nc", 6));
    EXPECT_EQ(decoded.as_array()[4].type(), RespType::NullBulkString);
    EXPECT_EQ(decoded.as_array()[5].type(), RespType::NullArray);
    EXPECT_EQ(decoded.as_array()[6].as_array()[0].as_string(), "inner_val");

    EXPECT_EQ(format_human(RespValue::simple_string("PONG")), "PONG");
    EXPECT_EQ(format_human(RespValue::error("ERR x")), "(error) ERR x");
    EXPECT_EQ(format_human(RespValue::integer_val(7)), "(integer) 7");
    EXPECT_EQ(format_human(RespValue::null_bulk()), "(nil)");
    EXPECT_EQ(format_human(RespValue::array_val({})), "(empty array)");
}

TEST(RespProtocolTest, ByteByByteFragmentationPipeliningLargePayloadAndErrors) {
    const std::string big_val(100'000, 'Z'); // 100 KB — far above legacy 255-byte buffer cap
    const std::array<std::string_view, 3> cmd1{"SET", "huge", big_val};
    const std::array<std::string_view, 2> cmd2{"GET", "huge"};
    const std::string pipelined = encode_resp_command(cmd1) + encode_resp_command(cmd2);

    // Feed 1 byte at a time for first 50 bytes, then remainder
    std::string buf;
    ParsedCommand parsed;
    std::string err;
    for (std::size_t i = 0; i < 50; ++i) {
        buf.push_back(pipelined[i]);
        EXPECT_EQ(parse_request(buf, parsed, err), ParseStatus::Incomplete);
    }
    buf.append(pipelined.substr(50));

    // Must parse BOTH pipelined commands cleanly in sequence
    EXPECT_EQ(parse_request(buf, parsed, err), ParseStatus::Ok);
    EXPECT_TRUE(parsed.is_resp);
    ASSERT_EQ(parsed.args.size(), 3u);
    EXPECT_EQ(parsed.args[2].size(), 100'000u);

    EXPECT_EQ(parse_request(buf, parsed, err), ParseStatus::Ok);
    ASSERT_EQ(parsed.args.size(), 2u);
    EXPECT_EQ(parsed.args[0], "GET");
    EXPECT_TRUE(buf.empty());

    // Inline quotes & escape sequences
    auto toks = tokenize_inline(R"(SET k "line1\nline2\t\"quoted\"" 'single quoted')");
    ASSERT_TRUE(toks.has_value());
    ASSERT_EQ(toks->size(), 4u);
    EXPECT_EQ((*toks)[2], "line1\nline2\t\"quoted\"");
    EXPECT_EQ((*toks)[3], "single quoted");

    // Malformed inputs
    EXPECT_FALSE(tokenize_inline("SET k \"unclosed").has_value());
    EXPECT_FALSE(tokenize_inline("SET k \"abc\"def").has_value());

    std::string bad_resp = "*notanumber\r\n";
    EXPECT_EQ(parse_request(bad_resp, parsed, err), ParseStatus::Error);

    std::string bad_crlf = "$3\r\nabcXX";
    RespValue dummy;
    EXPECT_EQ(parse_resp_value(bad_crlf, dummy, err), ParseStatus::Error);
}

// ============================================================================
// 10. Multi-Threaded Concurrency Stress Test
// ============================================================================

TEST(ConcurrencyTest, SixteenThreadsMixedReadsWritesAndDeletesStayConsistent) {
    Database db;
    CommandDispatcher disp(db);

    constexpr int kThreads = 16;
    constexpr int kOpsPerThread = 500;
    std::vector<std::jthread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&disp, t]() {
            for (int i = 0; i < kOpsPerThread; ++i) {
                (void)disp.execute(std::array<std::string, 2>{"INCR", "shared_counter"});
                (void)disp.execute(std::array<std::string, 3>{"RPUSH", "shared_list", std::to_string(t)});
                (void)disp.execute(std::array<std::string, 4>{"HSET", "shared_hash", "k_" + std::to_string(t), std::to_string(i)});
                (void)disp.execute(std::array<std::string, 3>{"SADD", "shared_set", "m_" + std::to_string(t * 1000 + i)});
                (void)disp.execute(std::array<std::string, 4>{"ZADD", "shared_zset", std::to_string(i), "z_" + std::to_string(t)});
                (void)disp.execute(std::array<std::string, 2>{"GET", "shared_counter"});
            }
        });
    }
    workers.clear(); // jthreads auto-join cleanly

    EXPECT_EQ(disp.execute(std::array<std::string, 2>{"GET", "shared_counter"}).as_string(),
              std::to_string(kThreads * kOpsPerThread));
    EXPECT_EQ(disp.execute(std::array<std::string, 2>{"LLEN", "shared_list"}).as_integer(),
              kThreads * kOpsPerThread);
    EXPECT_EQ(disp.execute(std::array<std::string, 2>{"HLEN", "shared_hash"}).as_integer(), kThreads);
    EXPECT_EQ(disp.execute(std::array<std::string, 2>{"SCARD", "shared_set"}).as_integer(),
              kThreads * kOpsPerThread);
    EXPECT_EQ(disp.execute(std::array<std::string, 2>{"ZCARD", "shared_zset"}).as_integer(), kThreads);
}

// ============================================================================
// 11. Live End-to-End Multi-Client TCP Tests (RESP2, Inline, Pipelining, 64KB, QUIT)
// ============================================================================

TEST(TcpEndToEndTest, MultiClientSharedStatePipeliningLargePayloadAndQuit) {
    SocketRuntime sock_runtime;
    Database db;
    TcpServer server(db, "127.0.0.1", 0);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.bound_port();
    ASSERT_GT(port, 0);

    std::jthread srv_thread([&server]() { server.run(); });

    auto connect_client = [port]() {
#ifdef _WIN32
        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        EXPECT_NE(s, INVALID_SOCKET);
#else
        int s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        EXPECT_GE(s, 0);
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        EXPECT_EQ(::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        return s;
    };

    auto send_all_raw = [](auto sock, std::string_view data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
#ifdef _WIN32
            int n = ::send(sock, data.data() + sent, static_cast<int>(data.size() - sent), 0);
#else
            ssize_t n = ::send(sock, data.data() + sent, data.size() - sent, 0);
#endif
            ASSERT_GT(n, 0);
            sent += static_cast<std::size_t>(n);
        }
    };

    auto recv_until = [](auto sock, std::size_t expected_min) -> std::string {
        std::string out;
        char buf[4096];
        while (out.size() < expected_min) {
#ifdef _WIN32
            int n = ::recv(sock, buf, static_cast<int>(sizeof(buf)), 0);
#else
            ssize_t n = ::recv(sock, buf, sizeof(buf), 0);
#endif
            if (n <= 0) break;
            out.append(buf, static_cast<std::size_t>(n));
        }
        return out;
    };

    // 1. Client 1 sends a pipelined RESP2 batch (SET + 64KB SET + GET)
    auto c1 = connect_client();
    const std::string payload64k(65536, 'A');
    const std::string batch =
        encode_resp_command(std::array<std::string_view, 3>{"SET", "shared", "from_resp"}) +
        encode_resp_command(std::array<std::string_view, 3>{"SET", "big", payload64k}) +
        encode_resp_command(std::array<std::string_view, 2>{"GET", "big"});
    send_all_raw(c1, batch);

    const std::string expected_big_resp = "+OK\r\n+OK\r\n$65536\r\n" + payload64k + "\r\n";
    EXPECT_EQ(recv_until(c1, expected_big_resp.size()), expected_big_resp);

    // 2. Client 2 connects with Inline plain-text, reads shared key, increments, and sends QUIT
    auto c2 = connect_client();
    send_all_raw(c2, "GET shared\r\n");
    EXPECT_EQ(recv_until(c2, 12), "\"from_resp\"\n");

    send_all_raw(c2, "INCR visits\r\n");
    EXPECT_EQ(recv_until(c2, 12), "(integer) 1\n");

    send_all_raw(c2, "QUIT\r\n");
    EXPECT_EQ(recv_until(c2, 3), "OK\n");

    // 3. Client 1 observes Client 2's write via RESP2
    send_all_raw(c1, encode_resp_command(std::array<std::string_view, 2>{"GET", "visits"}));
    EXPECT_EQ(recv_until(c1, 7), "$1\r\n1\r\n");

#ifdef _WIN32
    ::closesocket(c1);
    ::closesocket(c2);
#else
    ::close(c1);
    ::close(c2);
#endif

    server.stop();
}

// ============================================================================
// 12. Extra Production Edge-Case Tests (Combined Options, Escapes, Binary SQLite,
//     Multi-Threaded SQLite, Live TCP Multi-Client, Malformed RESP, TCP Restart)
// ============================================================================

TEST_F(RedisFixture, CombinedSetOptionsNegativeZScoresEscapedGlobsAndEmptyKeys) {
    // Combined SET NX + EX and XX + PX
    EXPECT_EQ(run({"SET", "combo", "v1", "NX", "EX", "60"}).as_string(), "OK");
    EXPECT_TRUE(run({"SET", "combo", "v2", "NX", "EX", "60"}).is_null());
    EXPECT_GT(run({"TTL", "combo"}).as_integer(), 30);

    EXPECT_EQ(run({"SET", "combo", "v2", "XX", "PX", "5000"}).as_string(), "OK");
    EXPECT_EQ(run({"GET", "combo"}).as_string(), "v2");
    EXPECT_LE(run({"PTTL", "combo"}).as_integer(), 5000);
    EXPECT_GT(run({"PTTL", "combo"}).as_integer(), 1000);

    // Negative ZSet scores & -0.0 normalized to "0"
    EXPECT_EQ(run({"ZADD", "scores", "-10.5", "neg", "-0.0", "zero", "42.25", "pos"}).as_integer(), 3);
    EXPECT_EQ(run({"ZSCORE", "scores", "zero"}).as_string(), "0");
    auto zr = run({"ZRANGE", "scores", "0", "-1", "WITHSCORES"});
    ASSERT_EQ(zr.as_array().size(), 6u);
    EXPECT_EQ(zr.as_array()[0].as_string(), "neg");
    EXPECT_EQ(zr.as_array()[1].as_string(), "-10.5");
    EXPECT_EQ(zr.as_array()[2].as_string(), "zero");
    EXPECT_EQ(zr.as_array()[3].as_string(), "0");
    EXPECT_EQ(zr.as_array()[4].as_string(), "pos");

    // Escaped glob metacharacters (\*, \?, \[)
    (void)run({"SET", "a*b", "star"});
    (void)run({"SET", "axb", "letter"});
    (void)run({"SET", "a?b", "qmark"});
    auto exact_star = run({"KEYS", R"(a\*b)"});
    ASSERT_EQ(exact_star.as_array().size(), 1u);
    EXPECT_EQ(exact_star.as_array()[0].as_string(), "a*b");
    auto exact_q = run({"KEYS", R"(a\?b)"});
    ASSERT_EQ(exact_q.as_array().size(), 1u);
    EXPECT_EQ(exact_q.as_array()[0].as_string(), "a?b");

    // Empty key name "" works cleanly
    EXPECT_EQ(run({"SET", "", "empty_key_val"}).as_string(), "OK");
    EXPECT_EQ(run({"GET", ""}).as_string(), "empty_key_val");
    EXPECT_EQ(run({"DEL", ""}).as_integer(), 1);
}

TEST(SqlitePersistenceTest, BinaryNullPayloadsAcrossAllFiveTypesAndEmptyKey) {
    TempDbGuard tmp("mini_redis_bin5");
    const std::string bkey("k\0key", 5);
    const std::string bval("v\0\r\nval", 7);
    const std::string bfield("f\0fld", 5);
    const std::string bmem("m\0mem", 5);

    {
        Database db1(std::make_unique<SqliteStorage>(tmp.path));
        CommandDispatcher d1(db1);
        (void)d1.execute(std::vector<std::string>{"SET", "", "empty_k_persisted"});
        (void)d1.execute(std::vector<std::string>{"SET", bkey, bval});
        (void)d1.execute(std::vector<std::string>{"RPUSH", "blist", bval, bmem});
        (void)d1.execute(std::vector<std::string>{"HSET", "bhash", bfield, bval});
        (void)d1.execute(std::vector<std::string>{"SADD", "bset", bmem});
        (void)d1.execute(std::vector<std::string>{"ZADD", "bzset", "-3.5", bmem});
    }

    {
        Database db2(std::make_unique<SqliteStorage>(tmp.path));
        CommandDispatcher d2(db2);
        EXPECT_EQ(d2.execute(std::vector<std::string>{"GET", ""}).as_string(), "empty_k_persisted");
        EXPECT_EQ(d2.execute(std::vector<std::string>{"GET", bkey}).as_string(), bval);

        auto lr = d2.execute(std::vector<std::string>{"LRANGE", "blist", "0", "-1"});
        ASSERT_EQ(lr.as_array().size(), 2u);
        EXPECT_EQ(lr.as_array()[0].as_string(), bval);
        EXPECT_EQ(lr.as_array()[1].as_string(), bmem);

        EXPECT_EQ(d2.execute(std::vector<std::string>{"HGET", "bhash", bfield}).as_string(), bval);
        EXPECT_EQ(d2.execute(std::vector<std::string>{"SISMEMBER", "bset", bmem}).as_integer(), 1);
        EXPECT_EQ(d2.execute(std::vector<std::string>{"ZSCORE", "bzset", bmem}).as_string(), "-3.5");
    }
}

TEST(SqlitePersistenceTest, MultiThreadedDurableWritesHaveNoBusyContention) {
    TempDbGuard tmp("mini_redis_mt_sql");
    constexpr int kThreads = 6;
    constexpr int kOps = 40;

    {
        Database db(std::make_unique<SqliteStorage>(tmp.path));
        CommandDispatcher disp(db);
        std::vector<std::jthread> workers;
        workers.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&disp, t]() {
                for (int i = 0; i < kOps; ++i) {
                    (void)disp.execute(std::array<std::string, 2>{"INCR", "durable_cnt"});
                    (void)disp.execute(std::array<std::string, 4>{
                        "HSET", "durable_h", "t" + std::to_string(t) + "_" + std::to_string(i), "ok"});
                }
            });
        }
    }

    // Reload from SQLite3 and verify every single durable write survived cleanly
    {
        Database db2(std::make_unique<SqliteStorage>(tmp.path));
        CommandDispatcher disp2(db2);
        EXPECT_EQ(disp2.execute(std::array<std::string, 2>{"GET", "durable_cnt"}).as_string(),
                  std::to_string(kThreads * kOps));
        EXPECT_EQ(disp2.execute(std::array<std::string, 2>{"HLEN", "durable_h"}).as_integer(),
                  kThreads * kOps);
    }
}

TEST(TcpEndToEndTest, FullTcpServerRestartPersistsStateViaSqlite) {
    TempDbGuard tmp("mini_redis_tcp_restart");
    SocketRuntime sock_runtime;

    auto send_cmd = [](std::uint16_t port, std::string_view wire, std::size_t min_bytes) -> std::string {
#ifdef _WIN32
        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        EXPECT_NE(s, INVALID_SOCKET);
#else
        int s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        EXPECT_GE(s, 0);
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        EXPECT_EQ(::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        ::send(s, wire.data(), static_cast<int>(wire.size()), 0);
        std::string out;
        char buf[1024];
        while (out.size() < min_bytes) {
            int n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
            if (n <= 0) break;
            out.append(buf, static_cast<std::size_t>(n));
        }
#ifdef _WIN32
        ::closesocket(s);
#else
        ::close(s);
#endif
        return out;
    };

    // Server instance #1: write over TCP
    {
        Database db1(std::make_unique<SqliteStorage>(tmp.path));
        TcpServer srv1(db1, "127.0.0.1", 0);
        ASSERT_TRUE(srv1.start());
        std::jthread t1([&srv1]() { srv1.run(); });

        std::string req =
            encode_resp_command(std::array<std::string_view, 3>{"SET", "persist_tcp", "survived"}) +
            encode_resp_command(std::array<std::string_view, 4>{"ZADD", "rank", "99", "ashot"});
        EXPECT_EQ(send_cmd(srv1.bound_port(), req, 9), "+OK\r\n:1\r\n");
        srv1.stop();
    }

    // Server instance #2: brand new TCP server loads the same SQLite3 file
    {
        Database db2(std::make_unique<SqliteStorage>(tmp.path));
        TcpServer srv2(db2, "127.0.0.1", 0);
        ASSERT_TRUE(srv2.start());
        std::jthread t2([&srv2]() { srv2.run(); });

        std::string req =
            encode_resp_command(std::array<std::string_view, 2>{"GET", "persist_tcp"}) +
            encode_resp_command(std::array<std::string_view, 3>{"ZSCORE", "rank", "ashot"});
        EXPECT_EQ(send_cmd(srv2.bound_port(), req, 22), "$8\r\nsurvived\r\n$2\r\n99\r\n");
        srv2.stop();
    }
}

TEST(TcpEndToEndTest, EightConcurrentTcpClientsShareServerWithoutRaces) {
    SocketRuntime sock_runtime;
    Database db;
    TcpServer server(db, "127.0.0.1", 0);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.bound_port();
    std::jthread srv_thread([&server]() { server.run(); });

    constexpr int kClients = 8;
    constexpr int kOpsPerClient = 50;

    {
        std::vector<std::jthread> clients;
        clients.reserve(kClients);
        for (int c = 0; c < kClients; ++c) {
            clients.emplace_back([port]() {
#ifdef _WIN32
                SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                ASSERT_NE(s, INVALID_SOCKET);
#else
                int s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                ASSERT_GE(s, 0);
#endif
                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(port);
                ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
                ASSERT_EQ(::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

                const std::string cmd = encode_resp_command(std::array<std::string_view, 2>{"INCR", "tcp_hits"});
                char buf[128];
                for (int i = 0; i < kOpsPerClient; ++i) {
                    ASSERT_GT(::send(s, cmd.data(), static_cast<int>(cmd.size()), 0), 0);
                    int n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
                    ASSERT_GT(n, 0);
                    EXPECT_EQ(buf[0], ':');
                }
#ifdef _WIN32
                ::closesocket(s);
#else
                ::close(s);
#endif
            });
        }
    }

    EXPECT_EQ(db.get("tcp_hits").as_string(), std::to_string(kClients * kOpsPerClient));
    server.stop();
}

TEST(TcpEndToEndTest, MalformedProtocolFramesReturnErrorsWithoutCrashingServer) {
    SocketRuntime sock_runtime;
    Database db;
    TcpServer server(db, "127.0.0.1", 0);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.bound_port();
    std::jthread srv_thread([&server]() { server.run(); });

    auto open_sock = [port]() {
#ifdef _WIN32
        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        EXPECT_NE(s, INVALID_SOCKET);
#else
        int s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        EXPECT_GE(s, 0);
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        EXPECT_EQ(::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        return s;
    };

    // Bad client sends garbage RESP framing and unclosed inline quote
    auto bad_client = open_sock();
    std::string garbage = "*not_a_number\r\n";
    ::send(bad_client, garbage.data(), static_cast<int>(garbage.size()), 0);
    char buf[256];
    int n = ::recv(bad_client, buf, static_cast<int>(sizeof(buf)), 0);
    ASSERT_GT(n, 0);
    std::string err_reply(buf, static_cast<std::size_t>(n));
    EXPECT_TRUE(err_reply.starts_with("-ERR Protocol error"));
    EXPECT_TRUE(err_reply.ends_with("\r\n"));

    // Healthy client connecting immediately afterward still gets normal +PONG
    auto good_client = open_sock();
    std::string ping = encode_resp_command(std::array<std::string_view, 1>{"PING"});
    ::send(good_client, ping.data(), static_cast<int>(ping.size()), 0);
    int n2 = ::recv(good_client, buf, static_cast<int>(sizeof(buf)), 0);
    ASSERT_GT(n2, 0);
    EXPECT_EQ(std::string(buf, static_cast<std::size_t>(n2)), "+PONG\r\n");

#ifdef _WIN32
    ::closesocket(bad_client);
    ::closesocket(good_client);
#else
    ::close(bad_client);
    ::close(good_client);
#endif

    server.stop();
}

} // namespace
} // namespace mini_redis
