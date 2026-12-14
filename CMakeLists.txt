cmake_minimum_required(VERSION 3.20)
project(ConnectX VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(CONNECTX_BUILD_GUI "Build Qt 6 desktop client if Qt6 Widgets is available" ON)
option(CONNECTX_BUILD_TESTS "Build GoogleTest unit and integration suite" ON)
option(CONNECTX_BUILD_BENCHMARKS "Build local load generator benchmark" ON)
option(CONNECTX_ENABLE_ASAN_UBSAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(CONNECTX_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

if(CONNECTX_ENABLE_ASAN_UBSAN AND CONNECTX_ENABLE_TSAN)
    message(FATAL_ERROR "Cannot enable both ASan/UBSan and TSan in the same build")
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

if(CONNECTX_ENABLE_ASAN_UBSAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
elseif(CONNECTX_ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
endif()

# Ensure Homebrew OpenSSL and Qt6 are discoverable without hardcoding user-specific paths
if(APPLE)
    execute_process(
        COMMAND brew --prefix
        OUTPUT_VARIABLE HOMEBREW_PREFIX
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(HOMEBREW_PREFIX)
        list(APPEND CMAKE_PREFIX_PATH "${HOMEBREW_PREFIX}")
        if(EXISTS "${HOMEBREW_PREFIX}/opt/openssl@3")
            list(APPEND CMAKE_PREFIX_PATH "${HOMEBREW_PREFIX}/opt/openssl@3")
        endif()
    endif()
endif()

find_package(Threads REQUIRED)
find_package(Boost REQUIRED CONFIG)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
if(TARGET SQLite3::SQLite3)
    set(CONNECTX_SQLITE_TARGET SQLite3::SQLite3)
else()
    set(CONNECTX_SQLITE_TARGET SQLite::SQLite3)
endif()
find_package(nlohmann_json REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBSODIUM REQUIRED IMPORTED_TARGET libsodium)

# POSIX teaching example
add_executable(connectx_echo_server examples/posix_echo/echo_server.cpp)
target_link_libraries(connectx_echo_server PRIVATE Threads::Threads)

add_executable(connectx_echo_client examples/posix_echo/echo_client.cpp)
target_link_libraries(connectx_echo_client PRIVATE Threads::Threads)

# Shared common library (protocol framing, crypto, config, logger, metrics, rate limiter)
add_library(connectx_common STATIC
    common/src/logger.cpp
    common/src/protocol.cpp
    common/src/rate_limiter.cpp
    common/src/security.cpp
)
target_include_directories(connectx_common PUBLIC common/include)
target_link_libraries(connectx_common PUBLIC
    nlohmann_json::nlohmann_json
    OpenSSL::Crypto
    PkgConfig::LIBSODIUM
    Threads::Threads
)

# SQLite persistence and single-writer executor
add_library(connectx_db STATIC
    database/src/db_executor.cpp
    database/src/sqlite_db.cpp
    database/src/store.cpp
)
target_include_directories(connectx_db PUBLIC database/include)
target_link_libraries(connectx_db PUBLIC
    connectx_common
    Boost::headers
    ${CONNECTX_SQLITE_TARGET}
)

# Server library and binary
add_library(connectx_server_lib STATIC
    server/src/auth_pool.cpp
    server/src/online_registry.cpp
    server/src/server.cpp
    server/src/session.cpp
)
target_include_directories(connectx_server_lib PUBLIC server/include)
target_link_libraries(connectx_server_lib PUBLIC
    connectx_common
    connectx_db
    Boost::headers
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

add_executable(connectx_server server/src/main.cpp)
target_link_libraries(connectx_server PRIVATE connectx_server_lib)

# Shared TLS client networking core
add_library(connectx_client_core STATIC
    client/src/client_core.cpp
)
target_include_directories(connectx_client_core PUBLIC client/include)
target_link_libraries(connectx_client_core PUBLIC
    connectx_common
    Boost::headers
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

# Terminal CLI client (independent of Qt)
add_executable(connectx_cli client/src/cli_main.cpp)
target_link_libraries(connectx_cli PRIVATE connectx_client_core)

# Optional Qt 6 Widgets Desktop Client
if(CONNECTX_BUILD_GUI)
    find_package(Qt6 COMPONENTS Widgets QUIET)
    if(Qt6_FOUND)
        add_executable(connectx_gui
            gui/include/cx/gui/chat_window.hpp
            gui/include/cx/gui/group_dialog.hpp
            gui/src/chat_window.cpp
            gui/src/group_dialog.cpp
            gui/src/gui_main.cpp
        )
        set_target_properties(connectx_gui PROPERTIES AUTOMOC ON)
        target_include_directories(connectx_gui PRIVATE gui/include)
        target_link_libraries(connectx_gui PRIVATE
            connectx_client_core
            Qt6::Widgets
        )
        message(STATUS "ConnectX GUI enabled: Qt6 ${Qt6_VERSION}")
    else()
        message(STATUS "Qt6 Widgets not found; skipping connectx_gui (CLI & server remain enabled)")
    endif()
endif()

# Local load generator benchmark
if(CONNECTX_BUILD_BENCHMARKS)
    add_executable(connectx_bench benchmarks/load_generator.cpp)
    target_link_libraries(connectx_bench PRIVATE
        connectx_server_lib
        connectx_client_core
    )
endif()

# GoogleTest unit & integration tests
if(CONNECTX_BUILD_TESTS)
    enable_testing()
    find_package(GTest REQUIRED)
    include(GoogleTest)

    add_executable(connectx_tests
        tests/test_framing_and_security.cpp
        tests/test_database_and_auth.cpp
        tests/test_integration_chat.cpp
        tests/test_resilience.cpp
        tests/test_benchmark_tracker.cpp
        tests/test_db_batching_and_concurrency.cpp
    )
    target_link_libraries(connectx_tests PRIVATE
        connectx_server_lib
        connectx_client_core
        GTest::gtest_main
    )
    target_compile_definitions(connectx_tests PRIVATE
        CONNECTX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )
    gtest_discover_tests(connectx_tests PROPERTIES TIMEOUT 60)
endif()
