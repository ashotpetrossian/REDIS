#pragma once

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace mini_redis {

// ============================================================================
// C++20 Transparent Heterogeneous Lookup for Unordered Containers
// Eliminates temporary std::string heap allocations on lookups using string_view.
// ============================================================================
struct TransparentStringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

template <typename Value>
using StringMap = std::unordered_map<std::string, Value, TransparentStringHash, std::equal_to<>>;

using StringSet = std::unordered_set<std::string, TransparentStringHash, std::equal_to<>>;

// C++20 aggregate overload set for std::visit (CTAD works automatically in C++20).
template <typename... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

// ============================================================================
// Strongly Typed Value Kinds & Time Units
// ============================================================================
enum class ValueType : std::uint8_t {
    String,
    List,
    Hash,
    Set,
    ZSet
};

using EpochMs = std::chrono::milliseconds;

[[nodiscard]] constexpr std::string_view value_type_to_string(ValueType type) noexcept {
    switch (type) {
        case ValueType::String: return "string";
        case ValueType::List:   return "list";
        case ValueType::Hash:   return "hash";
        case ValueType::Set:    return "set";
        case ValueType::ZSet:   return "zset";
    }
    return "none";
}

[[nodiscard]] constexpr std::optional<ValueType> string_to_value_type(std::string_view s) noexcept {
    if (s == "string") return ValueType::String;
    if (s == "list")   return ValueType::List;
    if (s == "hash")   return ValueType::Hash;
    if (s == "set")    return ValueType::Set;
    if (s == "zset")   return ValueType::ZSet;
    return std::nullopt;
}

// ============================================================================
// Zero-Allocation, Locale-Independent C++20 Numeric Parsing & Formatting
// ============================================================================
[[nodiscard]] inline std::optional<std::int64_t> parse_int64_exact(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] inline std::optional<double> parse_double_exact(std::string_view sv) noexcept {
    if (sv.empty()) {
        return std::nullopt;
    }
    double value = 0.0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || std::isnan(value)) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] inline std::string format_double_compact(double d) {
    if (d == 0.0) {
        return "0"; // Normalize -0.0 to "0"
    }
    char buf[64];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::general, 15);
    if (ec == std::errc{}) {
        return std::string(buf, ptr);
    }
    return std::to_string(d);
}

[[nodiscard]] inline std::string format_int64(std::int64_t v) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) {
        return std::string(buf, ptr);
    }
    return std::to_string(v);
}

} // namespace mini_redis
