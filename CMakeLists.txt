cmake_minimum_required(VERSION 3.20)
project(MiniRedis LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

include(FetchContent)

# ---------------------------------------------------------------------------
# 1. SQLite3 Amalgamation (Embedded Real SQL Database Engine)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    sqlite3_amalgamation
    URL https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite3_amalgamation)

add_library(sqlite3 STATIC
    "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c"
)
target_include_directories(sqlite3 PUBLIC "${sqlite3_amalgamation_SOURCE_DIR}")
target_compile_definitions(sqlite3 PUBLIC
    SQLITE_THREADSAFE=1
    SQLITE_ENABLE_FTS5
)
if (UNIX AND NOT APPLE)
    target_link_libraries(sqlite3 PUBLIC dl pthread)
endif()

# ---------------------------------------------------------------------------
# 2. Core Library (STL Engine + RESP2/Inline + SQLite3 Storage + TCP Server)
# ---------------------------------------------------------------------------
add_library(redis_core STATIC
    src/resp.cpp
    src/storage_sqlite.cpp
    src/database.cpp
    src/command_dispatcher.cpp
    src/tcp_server.cpp
)
target_include_directories(redis_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(redis_core PUBLIC sqlite3)

find_package(Threads REQUIRED)
target_link_libraries(redis_core PUBLIC Threads::Threads)

if (WIN32)
    target_link_libraries(redis_core PUBLIC ws2_32)
endif()

if (MSVC)
    target_compile_options(redis_core PRIVATE /W4 /permissive-)
else()
    target_compile_options(redis_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------------------
# 3. Executables: redis_server & redis_client
# ---------------------------------------------------------------------------
add_executable(redis_server src/server_main.cpp)
target_link_libraries(redis_server PRIVATE redis_core)

add_executable(redis_client src/client_main.cpp)
target_link_libraries(redis_client PRIVATE redis_core)

# ---------------------------------------------------------------------------
# 4. Benchmark Executable: redis_bench
# ---------------------------------------------------------------------------
add_executable(redis_bench bench/benchmark.cpp)
target_link_libraries(redis_bench PRIVATE redis_core)

# ---------------------------------------------------------------------------
# 5. GoogleTest Suite: redis_tests
# ---------------------------------------------------------------------------
option(BUILD_TESTING "Build GoogleTest suite" ON)
if (BUILD_TESTING)
    enable_testing()
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(googletest)

    add_executable(redis_tests tests/redis_tests.cpp)
    target_link_libraries(redis_tests PRIVATE redis_core GTest::gtest_main)
    if (MSVC)
        target_compile_options(redis_tests PRIVATE /W4)
    else()
        target_compile_options(redis_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    include(GoogleTest)
    gtest_discover_tests(redis_tests)
endif()
