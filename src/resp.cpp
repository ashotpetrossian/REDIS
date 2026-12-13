#include "redis/resp.hpp"
#include "redis/types.hpp"

#include <cctype>
#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mini_redis {

namespace {

constexpr std::size_t kMaxBulkSize = 64ULL * 1024ULL * 1024ULL; // 64 MiB safety cap
constexpr std::int64_t kMaxArrayElements = 1'000'000;

void append_uint(std::string& out, std::size_t value) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec == std::errc{}) {
        out.append(buf, ptr);
    }
}

void append_int(std::string& out, std::int64_t value) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec == std::errc{}) {
        out.append(buf, ptr);
    }
}

void serialize_into(const RespValue& val, std::string& out) {
    std::visit(Overloaded{
        [&](const RespValue::NullBulk&) {
            out.append("$-1\r\n");
        },
        [&](const RespValue::NullArray&) {
            out.append("*-1\r\n");
        },
        [&](const RespValue::SimpleString& s) {
            out.push_back('+');
            out.append(s.value);
            out.append("\r\n");
        },
        [&](const RespValue::Error& e) {
            out.push_back('-');
            out.append(e.message);
            out.append("\r\n");
        },
        [&](std::int64_t n) {
            out.push_back(':');
            append_int(out, n);
            out.append("\r\n");
        },
        [&](const RespValue::BulkString& b) {
            out.push_back('$');
            append_uint(out, b.value.size());
            out.append("\r\n");
            out.append(b.value);
            out.append("\r\n");
        },
        [&](const RespValue::Array& arr) {
            out.push_back('*');
            append_uint(out, arr.elements.size());
            out.append("\r\n");
            for (const auto& elem : arr.elements) {
                serialize_into(elem, out);
            }
        }
    }, val.storage());
}

void format_human_into(const RespValue& val, std::string& out) {
    std::visit(Overloaded{
        [&](const RespValue::NullBulk&)  { out.append("(nil)"); },
        [&](const RespValue::NullArray&) { out.append("(nil)"); },
        [&](const RespValue::SimpleString& s) { out.append(s.value); },
        [&](const RespValue::Error& e) {
            out.append("(error) ");
            out.append(e.message);
        },
        [&](std::int64_t n) {
            out.append("(integer) ");
            append_int(out, n);
        },
        [&](const RespValue::BulkString& b) {
            out.push_back('"');
            out.append(b.value);
            out.push_back('"');
        },
        [&](const RespValue::Array& arr) {
            if (arr.elements.empty()) {
                out.append("(empty array)");
                return;
            }
            for (std::size_t i = 0; i < arr.elements.size(); ++i) {
                if (i > 0) {
                    out.push_back('\n');
                }
                append_uint(out, i + 1);
                out.append(") ");
                format_human_into(arr.elements[i], out);
            }
        }
    }, val.storage());
}

template <typename Range>
[[nodiscard]] std::string encode_command_impl(const Range& args) {
    std::size_t estimated = 16;
    for (const auto& a : args) {
        estimated += a.size() + 12;
    }
    std::string out;
    out.reserve(estimated);
    out.push_back('*');
    append_uint(out, args.size());
    out.append("\r\n");
    for (const auto& a : args) {
        out.push_back('$');
        append_uint(out, a.size());
        out.append("\r\n");
        out.append(a);
        out.append("\r\n");
    }
    return out;
}

[[nodiscard]] ParseStatus parse_resp_at(std::string_view buf, std::size_t& pos,
                                        RespValue& out, std::string& err_msg) {
    if (pos >= buf.size()) {
        return ParseStatus::Incomplete;
    }

    const char prefix = buf[pos];
    const auto crlf = buf.find("\r\n", pos + 1);
    if (crlf == std::string_view::npos) {
        return ParseStatus::Incomplete;
    }

    const std::string_view line = buf.substr(pos + 1, crlf - (pos + 1));

    switch (prefix) {
        case '+': {
            out = RespValue::simple_string(line);
            pos = crlf + 2;
            return ParseStatus::Ok;
        }
        case '-': {
            out = RespValue::error(line);
            pos = crlf + 2;
            return ParseStatus::Ok;
        }
        case ':': {
            const auto n = parse_int64_exact(line);
            if (!n) {
                err_msg = "ERR Protocol error: invalid integer";
                return ParseStatus::Error;
            }
            out = RespValue::integer_val(*n);
            pos = crlf + 2;
            return ParseStatus::Ok;
        }
        case '$': {
            const auto len = parse_int64_exact(line);
            if (!len) {
                err_msg = "ERR Protocol error: invalid bulk length";
                return ParseStatus::Error;
            }
            if (*len == -1) {
                out = RespValue::null_bulk();
                pos = crlf + 2;
                return ParseStatus::Ok;
            }
            if (*len < 0 || static_cast<std::size_t>(*len) > kMaxBulkSize) {
                err_msg = "ERR Protocol error: bulk length out of range";
                return ParseStatus::Error;
            }
            const auto ulen = static_cast<std::size_t>(*len);
            const std::size_t data_start = crlf + 2;
            const std::size_t needed = data_start + ulen + 2;
            if (buf.size() < needed) {
                return ParseStatus::Incomplete;
            }
            if (buf[data_start + ulen] != '\r' || buf[data_start + ulen + 1] != '\n') {
                err_msg = "ERR Protocol error: missing CRLF after bulk string";
                return ParseStatus::Error;
            }
            out = RespValue::bulk_string(buf.substr(data_start, ulen));
            pos = needed;
            return ParseStatus::Ok;
        }
        case '*': {
            const auto count = parse_int64_exact(line);
            if (!count) {
                err_msg = "ERR Protocol error: invalid multibulk length";
                return ParseStatus::Error;
            }
            if (*count == -1) {
                out = RespValue::null_array();
                pos = crlf + 2;
                return ParseStatus::Ok;
            }
            if (*count < 0 || *count > kMaxArrayElements) {
                err_msg = "ERR Protocol error: multibulk length out of range";
                return ParseStatus::Error;
            }
            std::size_t cursor = crlf + 2;
            std::vector<RespValue> elements;
            elements.reserve(static_cast<std::size_t>(*count));
            for (std::int64_t i = 0; i < *count; ++i) {
                RespValue elem;
                const ParseStatus st = parse_resp_at(buf, cursor, elem, err_msg);
                if (st != ParseStatus::Ok) {
                    return st;
                }
                elements.push_back(std::move(elem));
            }
            out = RespValue::array_val(std::move(elements));
            pos = cursor;
            return ParseStatus::Ok;
        }
        default:
            err_msg = "ERR Protocol error: unexpected RESP prefix";
            return ParseStatus::Error;
    }
}

} // namespace

std::string serialize_resp(const RespValue& val) {
    std::string out;
    out.reserve(64);
    serialize_into(val, out);
    return out;
}

std::string format_human(const RespValue& val) {
    std::string out;
    out.reserve(64);
    format_human_into(val, out);
    return out;
}

std::string encode_resp_command(std::span<const std::string> args) {
    return encode_command_impl(args);
}

std::string encode_resp_command(std::span<const std::string_view> args) {
    return encode_command_impl(args);
}

std::optional<std::vector<std::string>> tokenize_inline(std::string_view line) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    const std::size_t n = line.size();

    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(line[i]))) {
            ++i;
        }
        if (i >= n) {
            break;
        }

        std::string current;
        if (line[i] == '"' || line[i] == '\'') {
            const char quote = line[i++];
            bool closed = false;
            while (i < n) {
                const char c = line[i++];
                if (c == quote) {
                    closed = true;
                    break;
                }
                if (c == '\\' && quote == '"' && i < n) {
                    const char next = line[i++];
                    switch (next) {
                        case 'n':  current.push_back('\n'); break;
                        case 'r':  current.push_back('\r'); break;
                        case 't':  current.push_back('\t'); break;
                        case '"':  current.push_back('"');  break;
                        case '\\': current.push_back('\\'); break;
                        default:   current.push_back(next); break;
                    }
                } else {
                    current.push_back(c);
                }
            }
            if (!closed) {
                return std::nullopt;
            }
            if (i < n && !std::isspace(static_cast<unsigned char>(line[i]))) {
                return std::nullopt;
            }
            tokens.push_back(std::move(current));
        } else {
            while (i < n && !std::isspace(static_cast<unsigned char>(line[i]))) {
                current.push_back(line[i++]);
            }
            tokens.push_back(std::move(current));
        }
    }

    return tokens;
}

ParseStatus parse_request(std::string& buffer, ParsedCommand& out, std::string& err_msg) {
    if (buffer.empty()) {
        return ParseStatus::Incomplete;
    }

    if (buffer[0] == '*') {
        out.is_resp = true;
        std::size_t pos = 0;
        RespValue val;
        const ParseStatus st = parse_resp_at(buffer, pos, val, err_msg);
        if (st != ParseStatus::Ok) {
            return st;
        }
        auto* arr = std::get_if<RespValue::Array>(&val.storage());
        if (!arr) {
            err_msg = "ERR Protocol error: expected RESP array";
            return ParseStatus::Error;
        }
        out.args.clear();
        out.args.reserve(arr->elements.size());
        for (auto& elem : arr->elements) {
            if (auto* b = std::get_if<RespValue::BulkString>(&elem.storage())) {
                out.args.push_back(std::move(b->value));
            } else if (auto* s = std::get_if<RespValue::SimpleString>(&elem.storage())) {
                out.args.push_back(std::move(s->value));
            } else {
                err_msg = "ERR Protocol error: command arguments must be bulk strings";
                return ParseStatus::Error;
            }
        }
        out.is_resp = true;
        buffer.erase(0, pos);
        return ParseStatus::Ok;
    }

    const auto nl = buffer.find('\n');
    if (nl == std::string::npos) {
        return ParseStatus::Incomplete;
    }
    std::string_view line(buffer.data(), nl);
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }

    auto tokens = tokenize_inline(line);
    buffer.erase(0, nl + 1);
    if (!tokens) {
        err_msg = "ERR Protocol error: unbalanced quotes in request";
        return ParseStatus::Error;
    }
    out.args = std::move(*tokens);
    out.is_resp = false;
    return ParseStatus::Ok;
}

ParseStatus parse_resp_value(std::string& buffer, RespValue& out, std::string& err_msg) {
    std::size_t pos = 0;
    const ParseStatus st = parse_resp_at(buffer, pos, out, err_msg);
    if (st == ParseStatus::Ok) {
        buffer.erase(0, pos);
    }
    return st;
}

} // namespace mini_redis
