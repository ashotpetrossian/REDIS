#pragma once

#include "redis/database.hpp"
#include "redis/resp.hpp"
#include "redis/types.hpp"

#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace mini_redis {

class CommandDispatcher {
public:
    explicit CommandDispatcher(Database& db);

    // Execute a parsed command (case-insensitive command name) with zero unnecessary argument copies.
    [[nodiscard]] RespValue execute(std::span<const std::string> args);

private:
    using Handler = std::function<RespValue(std::span<const std::string>)>;

    Database& db_;
    StringMap<Handler> handlers_;

    void register_commands();
    [[nodiscard]] static std::string to_upper(std::string_view s);
};

} // namespace mini_redis
