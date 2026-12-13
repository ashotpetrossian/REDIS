#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mini_redis {

enum class RespType : std::uint8_t {
    NullBulkString,
    NullArray,
    SimpleString,
    Error,
    Integer,
    BulkString,
    Array
};

// Space-efficient tagged union representing any RESP2 value.
// Invalid state combinations (e.g., an Integer carrying a vector) are unrepresentable.
class RespValue {
public:
    struct NullBulk {};
    struct NullArray {};
    struct SimpleString { std::string value; };
    struct Error { std::string message; };
    struct BulkString { std::string value; };
    struct Array { std::vector<RespValue> elements; };

    using Storage = std::variant<
        NullBulk,
        NullArray,
        SimpleString,
        Error,
        std::int64_t,
        BulkString,
        Array>;

    RespValue() = default;
    explicit RespValue(Storage data) noexcept : data_(std::move(data)) {}

    [[nodiscard]] static RespValue simple_string(std::string_view sv) {
        return RespValue{SimpleString{std::string{sv}}};
    }

    template <std::same_as<std::string> S>
    [[nodiscard]] static RespValue simple_string(S&& s) noexcept {
        return RespValue{SimpleString{std::move(s)}};
    }

    [[nodiscard]] static RespValue error(std::string_view msg) {
        return RespValue{Error{std::string{msg}}};
    }

    template <std::same_as<std::string> S>
    [[nodiscard]] static RespValue error(S&& msg) noexcept {
        return RespValue{Error{std::move(msg)}};
    }

    [[nodiscard]] static RespValue integer_val(std::int64_t n) noexcept {
        return RespValue{n};
    }

    [[nodiscard]] static RespValue bulk_string(std::string_view sv) {
        return RespValue{BulkString{std::string{sv}}};
    }

    template <std::same_as<std::string> S>
    [[nodiscard]] static RespValue bulk_string(S&& s) noexcept {
        return RespValue{BulkString{std::move(s)}};
    }

    [[nodiscard]] static RespValue null_bulk() noexcept {
        return RespValue{NullBulk{}};
    }

    [[nodiscard]] static RespValue null_array() noexcept {
        return RespValue{NullArray{}};
    }

    [[nodiscard]] static RespValue array_val(std::vector<RespValue> items) noexcept {
        return RespValue{Array{std::move(items)}};
    }

    [[nodiscard]] constexpr RespType type() const noexcept {
        return static_cast<RespType>(data_.index());
    }

    [[nodiscard]] constexpr bool is_null() const noexcept {
        return type() == RespType::NullBulkString || type() == RespType::NullArray;
    }

    [[nodiscard]] constexpr bool is_error() const noexcept {
        return type() == RespType::Error;
    }

    [[nodiscard]] const Storage& storage() const noexcept { return data_; }
    [[nodiscard]] Storage& storage() noexcept { return data_; }

    [[nodiscard]] std::string_view as_string() const noexcept {
        if (const auto* s = std::get_if<SimpleString>(&data_)) return s->value;
        if (const auto* e = std::get_if<Error>(&data_))        return e->message;
        if (const auto* b = std::get_if<BulkString>(&data_))   return b->value;
        return {};
    }

    [[nodiscard]] std::int64_t as_integer() const noexcept {
        if (const auto* n = std::get_if<std::int64_t>(&data_)) return *n;
        return 0;
    }

    [[nodiscard]] const std::vector<RespValue>& as_array() const noexcept {
        static const std::vector<RespValue> kEmpty;
        if (const auto* a = std::get_if<Array>(&data_)) return a->elements;
        return kEmpty;
    }

private:
    Storage data_{NullBulk{}};
};

enum class ParseStatus : std::uint8_t {
    Ok,
    Incomplete,
    Error
};

struct ParsedCommand {
    std::vector<std::string> args;
    bool is_resp = false; // true = RESP2 wire framing, false = inline plain-text
};

// Serialize a RespValue into standard RESP2 wire bytes (e.g., +OK\r\n, :42\r\n, $5\r\nAshot\r\n).
[[nodiscard]] std::string serialize_resp(const RespValue& val);

// Format a RespValue into human-readable CLI output (matching official redis-cli).
[[nodiscard]] std::string format_human(const RespValue& val);

// Encode a sequence of command arguments into a RESP2 Array wire request.
[[nodiscard]] std::string encode_resp_command(std::span<const std::string> args);
[[nodiscard]] std::string encode_resp_command(std::span<const std::string_view> args);

// Split a human-typed CLI line into tokens, supporting "quoted" and 'quoted' strings.
// Returns std::nullopt on unclosed quotes or malformed quoting.
[[nodiscard]] std::optional<std::vector<std::string>> tokenize_inline(std::string_view line);

// Parse one complete command (either RESP2 Array starting with '*' or Inline line ending with '\n')
// from the front of `buffer`. On ParseStatus::Ok, removes the consumed bytes from `buffer`.
[[nodiscard]] ParseStatus parse_request(std::string& buffer, ParsedCommand& out, std::string& err_msg);

// Parse one complete RESP2 reply value from the front of `buffer` (used by redis_client).
[[nodiscard]] ParseStatus parse_resp_value(std::string& buffer, RespValue& out, std::string& err_msg);

} // namespace mini_redis
