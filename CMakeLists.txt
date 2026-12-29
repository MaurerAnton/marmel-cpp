# SPDX-License-Identifier: AGPL-3.0-only
cmake_minimum_required(VERSION 3.20)
project(marmel-cpp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MARMEL_BUILD_TESTS "Build unit and integration test suites" ON)
option(MARMEL_BUILD_ZIM_SEARCH "Build bundled crates/zim-search library and CLI" ON)
option(MARMEL_WARNINGS_AS_ERRORS "Treat compiler warnings as errors (-Werror)" OFF)
option(MARMEL_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# Dependencies
find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(LibLZMA REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# PCRE2 (libpcre2-8) via pkg-config or direct find
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(PCRE2 QUIET IMPORTED_TARGET libpcre2-8)
    pkg_check_modules(ZSTD QUIET IMPORTED_TARGET libzstd)
endif()

if(TARGET PkgConfig::PCRE2)
    add_library(marmel::pcre2 ALIAS PkgConfig::PCRE2)
else()
    find_path(PCRE2_INCLUDE_DIR NAMES pcre2.h REQUIRED)
    find_library(PCRE2_LIBRARY NAMES pcre2-8 REQUIRED)
    add_library(marmel_pcre2_iface INTERFACE)
    target_include_directories(marmel_pcre2_iface INTERFACE "${PCRE2_INCLUDE_DIR}")
    target_link_libraries(marmel_pcre2_iface INTERFACE "${PCRE2_LIBRARY}")
    add_library(marmel::pcre2 ALIAS marmel_pcre2_iface)
endif()

if(TARGET PkgConfig::ZSTD)
    add_library(marmel::zstd ALIAS PkgConfig::ZSTD)
else()
    find_path(ZSTD_INCLUDE_DIR NAMES zstd.h REQUIRED)
    find_library(ZSTD_LIBRARY NAMES zstd REQUIRED)
    add_library(marmel_zstd_iface INTERFACE)
    target_include_directories(marmel_zstd_iface INTERFACE "${ZSTD_INCLUDE_DIR}")
    target_link_libraries(marmel_zstd_iface INTERFACE "${ZSTD_LIBRARY}")
    add_library(marmel::zstd ALIAS marmel_zstd_iface)
endif()

# Common compiler options
add_library(marmel_compile_options INTERFACE)
target_compile_features(marmel_compile_options INTERFACE cxx_std_20)
target_compile_options(marmel_compile_options INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wformat=2
)
if(MARMEL_WARNINGS_AS_ERRORS)
    target_compile_options(marmel_compile_options INTERFACE -Werror)
endif()
if(MARMEL_ENABLE_SANITIZERS)
    target_compile_options(marmel_compile_options INTERFACE
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-optimize-sibling-calls
    )
    target_link_options(marmel_compile_options INTERFACE
        -fsanitize=address,undefined
    )
endif()

# Generate embedded C++20 prompt literals from verbatim upstream prompts/**/*.md
set(MARMEL_GENERATED_ROOT "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(MARMEL_EMBEDDED_PROMPTS_HPP "${MARMEL_GENERATED_ROOT}/marmel/generated/embedded_prompts.hpp")
file(GLOB_RECURSE MARMEL_PROMPT_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/prompts/*.md")

add_custom_command(
    OUTPUT "${MARMEL_EMBEDDED_PROMPTS_HPP}"
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_prompts.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/prompts"
            "${MARMEL_EMBEDDED_PROMPTS_HPP}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_prompts.py" ${MARMEL_PROMPT_FILES}
    COMMENT "Embedding upstream prompts/**/*.md into embedded_prompts.hpp"
    VERBATIM
)
add_custom_target(marmel_embed_prompts DEPENDS "${MARMEL_EMBEDDED_PROMPTS_HPP}")

# Core static library mirroring upstream single marmennill crate
set(MARMEL_LIB_SOURCES
    # Core utilities, config, prompts, domain types
    src/json.cpp
    src/toml.cpp
    src/regex_util.cpp
    src/async_util.cpp
    src/text_util.cpp
    src/task_id.cpp
    src/tool_names.cpp
    src/plan_parse.cpp
    src/markers.cpp
    src/tool_args.cpp
    src/types.cpp
    src/config.cpp
    src/prompts.cpp
    src/debug_log.cpp

    # Network & LLM streaming
    src/net/http.cpp
    src/net/sse.cpp
    src/llm/thinking.cpp
    src/llm/client.cpp
    src/llm/stream.cpp

    # MCP client (stdio + Streamable HTTP/SSE + on-demand manager)
    src/mcp/protocol.cpp
    src/mcp/http.cpp
    src/mcp/client.cpp

    # Harness: workspace, fs, search, plan, sleep, monitor, PTY, sandboxes
    src/harness/common.cpp
    src/harness/workspace.cpp
    src/harness/fs.cpp
    src/harness/search.cpp
    src/harness/plan.cpp
    src/harness/sleep.cpp
    src/harness/monitor.cpp
    src/harness/pty.cpp
    src/harness/sandbox.cpp
    src/harness/sbpl.cpp
    src/harness/harness.cpp

    # Manager: context engine, phase state machine, bounds/watchdogs
    src/manager/context.cpp
    src/manager/phase.cpp
    src/manager/loop.cpp

    # Session: durable bundle format, time projection, capture, worker journal, commit, restore
    src/session/format.cpp
    src/session/time.cpp
    src/session/manager_capture.cpp
    src/session/worker_journal.cpp
    src/session/commit.cpp
    src/session/restore.cpp

    # Orchestrator: bus, registry, pool, workers, notice, preemption, steer, delegate
    src/orchestrator/bus.cpp
    src/orchestrator/registry.cpp
    src/orchestrator/pool.cpp
    src/orchestrator/workers.cpp
    src/orchestrator/notice.cpp
    src/orchestrator/preemption.cpp
    src/orchestrator/steer.cpp
    src/orchestrator/delegate.cpp

    # Agents: built-in roles, catalog, prompt builder, validation, runner
    src/agents/roles.cpp
    src/agents/catalog.cpp
    src/agents/prompt_builder.cpp
    src/agents/validation.cpp
    src/agents/runner.cpp

    # UI: transcript, helpers, raw mode, bridge, session runner, interactive TUI
    src/ui/transcript.cpp
    src/ui/helpers.cpp
    src/ui/raw.cpp
    src/ui/bridge.cpp
    src/ui/session.cpp
    src/ui/tui/backend.cpp
    src/ui/tui/state.cpp
    src/ui/tui/layout.cpp
    src/ui/tui/theme.cpp
    src/ui/tui/formatting.cpp
    src/ui/tui/tui.cpp
)

add_library(marmel_lib STATIC ${MARMEL_LIB_SOURCES})
add_dependencies(marmel_lib marmel_embed_prompts)

target_include_directories(marmel_lib
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${MARMEL_GENERATED_ROOT}"
)

target_link_libraries(marmel_lib
    PUBLIC
        marmel_compile_options
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
        marmel::pcre2
        Threads::Threads
)

if(UNIX AND NOT APPLE)
    target_link_libraries(marmel_lib PUBLIC util)
endif()

# Main marmel CLI executable
add_executable(marmel apps/marmel_main.cpp)
target_link_libraries(marmel PRIVATE marmel_lib)

# Bundled zim-search crate
if(MARMEL_BUILD_ZIM_SEARCH AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/crates/zim-search/CMakeLists.txt")
    add_subdirectory(crates/zim-search)
endif()

# Unit & Integration Tests
if(MARMEL_BUILD_TESTS)
    enable_testing()

    add_library(marmel_test_common STATIC
        tests/common/mock_http_server.cpp
    )
    target_include_directories(marmel_test_common
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    )
    target_link_libraries(marmel_test_common
        PUBLIC
            marmel_lib
    )

    function(marmel_add_test target_name source_file)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${source_file}")
            add_executable(${target_name} "${source_file}")
            target_link_libraries(${target_name} PRIVATE marmel_test_common)
            target_compile_definitions(${target_name} PRIVATE
                MARMEL_BINARY_PATH="$<TARGET_FILE:marmel>"
                MARMEL_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
            )
            add_test(NAME ${target_name} COMMAND ${target_name})
        endif()
    endfunction()

    marmel_add_test(test_core tests/test_core.cpp)
    marmel_add_test(test_net_llm tests/test_net_llm.cpp)
    marmel_add_test(test_mcp tests/test_mcp.cpp)
    marmel_add_test(test_harness tests/test_harness.cpp)
    marmel_add_test(test_orchestrator_pool tests/test_orchestrator_pool.cpp)
    marmel_add_test(test_agents_validation tests/test_agents_validation.cpp)
    marmel_add_test(test_manager_session tests/test_manager_session.cpp)
    marmel_add_test(test_ui_tui tests/test_ui_tui.cpp)
    marmel_add_test(test_session_restore_matrix tests/test_session_restore_matrix.cpp)
    marmel_add_test(test_validation_and_roles tests/test_validation_and_roles.cpp)
    marmel_add_test(test_orchestrator_concurrency tests/test_orchestrator_concurrency.cpp)
    marmel_add_test(test_tui_session_e2e tests/test_tui_session_e2e.cpp)
    marmel_add_test(test_harness_git_seatbelt tests/test_harness_git_seatbelt.cpp)

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cli_e2e.cpp")
        add_executable(test_cli_e2e tests/test_cli_e2e.cpp)
        target_link_libraries(test_cli_e2e PRIVATE marmel_test_common)
        add_dependencies(test_cli_e2e marmel)
        target_compile_definitions(test_cli_e2e PRIVATE
            MARMEL_BINARY_PATH="$<TARGET_FILE:marmel>"
            MARMEL_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        )
        if(MARMEL_BUILD_ZIM_SEARCH AND TARGET zim_search_lib AND TARGET zim-search)
            target_link_libraries(test_cli_e2e PRIVATE zim_search_lib)
            add_dependencies(test_cli_e2e zim-search)
            target_compile_definitions(test_cli_e2e PRIVATE
                MARMEL_HAVE_ZIM_SEARCH=1
                ZIM_SEARCH_BINARY_PATH="$<TARGET_FILE:zim-search>"
            )
        endif()
        add_test(NAME test_cli_e2e COMMAND test_cli_e2e)
    endif()

    if(MARMEL_BUILD_ZIM_SEARCH AND TARGET zim_search_lib AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/crates/zim-search/tests/test_zim_search.cpp")
        add_executable(test_zim_search crates/zim-search/tests/test_zim_search.cpp)
        target_link_libraries(test_zim_search PRIVATE zim_search_lib marmel_test_common)
        add_test(NAME test_zim_search COMMAND test_zim_search)
    endif()
endif()
