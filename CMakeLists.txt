cmake_minimum_required(VERSION 3.20)
project(revet C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ── Build Type (if not already set) ───────────────────────────────────────────
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ── Speed Boosts ──────────────────────────────────────────────────────────────
find_program(CCACHE_EXE NAMES "ccache")
if(CCACHE_EXE)
    execute_process(COMMAND ${CCACHE_EXE} --version RESULT_VARIABLE CCACHE_RESULT OUTPUT_QUIET ERROR_QUIET)
    if(CCACHE_RESULT EQUAL 0)
        set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_EXE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_EXE}")
    endif()
endif()

# ── Dependencies: vendored (libsodium, simdjson, ctre) + system/Conan (curl) ──
set(REVET_BUILDING_FRAMEWORK ON)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/vendor.cmake)

# ── Codegen tool: built once here; app builds reuse it from <framework>/prebuilt ──
file(GLOB CODEGEN_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/cmake/codegen/*.cpp)
add_executable(revet_codegen_tool ${CODEGEN_SOURCES})
target_link_libraries(revet_codegen_tool PRIVATE ctre::ctre)
set_target_properties(revet_codegen_tool PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tools)

# ── revet CLI (cli/): the `revet` command, installed to <framework>/prebuilt/bin ──
find_package(Threads REQUIRED)
file(GLOB REVET_CLI_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/cli/*.cpp)
list(FILTER REVET_CLI_SOURCES EXCLUDE REGEX "/main\\.cpp$")
add_library(revet_cli_core STATIC ${REVET_CLI_SOURCES})
target_include_directories(revet_cli_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(revet_cli_core PUBLIC ctre::ctre ftxui::component ftxui::dom ftxui::screen Threads::Threads)
target_compile_options(revet_cli_core PRIVATE -Wall -Wextra)
target_compile_definitions(revet_cli_core PRIVATE REVET_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_executable(revet_cli ${CMAKE_CURRENT_SOURCE_DIR}/cli/main.cpp)
target_link_libraries(revet_cli PRIVATE revet_cli_core)
set_target_properties(revet_cli PROPERTIES OUTPUT_NAME revet RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tools)
install(TARGETS revet_cli RUNTIME DESTINATION bin)

# `cmake --install build --prefix <framework>/prebuilt` (install.sh does this) gives app
# builds the tool and the vendored static libs, so they compile none of them.
install(TARGETS revet_codegen_tool RUNTIME DESTINATION bin)
install(TARGETS simdjson_vendor ARCHIVE DESTINATION lib)
install(FILES ${REVET_SODIUM_PREFIX}/lib/libsodium.a DESTINATION lib)
install(DIRECTORY ${REVET_SODIUM_PREFIX}/include/ DESTINATION include)
# Conan installs Release packages; map Debug/RelWithDebInfo builds to use them too.
set(CMAKE_MAP_IMPORTED_CONFIG_DEBUG Release)
set(CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release)
list(APPEND CMAKE_PREFIX_PATH "${CMAKE_BINARY_DIR}/conan" "${CMAKE_CURRENT_SOURCE_DIR}/build/conan")
find_package(OpenSSL QUIET CONFIG)
if(NOT OpenSSL_FOUND)
    find_package(OpenSSL REQUIRED)
endif()
find_package(CURL QUIET CONFIG)
if(NOT CURL_FOUND)
    find_package(CURL REQUIRED)
endif()
find_package(ZLIB QUIET CONFIG)
if(NOT ZLIB_FOUND)
    find_package(ZLIB REQUIRED)
endif()

# ── Target: revet_core (Framework library) ──────────────────────────────────
add_library(revet_core src/http_client.cpp src/json.cpp src/webauthn.cpp src/mail.cpp src/compression.cpp src/reactor.cpp)
target_include_directories(revet_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(revet_core PUBLIC libsodium::libsodium CURL::libcurl simdjson::simdjson ctre::ctre ZLIB::ZLIB OpenSSL::Crypto)
if(TARGET zlibng::zlibng)
    message(STATUS "Revet: using vendored zlib-ng for gzip compression")
    target_link_libraries(revet_core PUBLIC zlibng::zlibng)
    install(FILES ${REVET_ZLIBNG_PREFIX}/lib/libz-ng.a DESTINATION lib)
    install(DIRECTORY ${REVET_ZLIBNG_PREFIX}/include/ DESTINATION include)
endif()
target_compile_options(revet_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
install(TARGETS revet_core ARCHIVE DESTINATION lib)  # prebuilt/lib: apps link it instead of compiling src/*.cpp

if(APPLE)
    target_link_options(revet_core INTERFACE -Wl,-dead_strip)
elseif(UNIX)
    target_compile_options(revet_core PUBLIC -ffunction-sections -fdata-sections)
    target_link_options(revet_core INTERFACE -Wl,--gc-sections)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(revet_core PUBLIC -fno-omit-frame-pointer)
endif()

option(REVET_LTO "Enable ThinLTO/LTO for Release builds" OFF)
if(REVET_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(revet_core PUBLIC -flto=thin)
        target_link_options(revet_core PUBLIC -flto=thin)
    else()
        target_compile_options(revet_core PUBLIC -flto)
        target_link_options(revet_core PUBLIC -flto)
    endif()
endif()

option(REVET_PGO_GENERATE "Instrument Release builds for Profile-Guided Optimization" OFF)
set(REVET_PGO_USE "" CACHE FILEPATH "Path to merged PGO .profdata (Clang) or profile dir (GCC)")
if(REVET_PGO_GENERATE AND NOT REVET_PGO_USE STREQUAL "")
    message(FATAL_ERROR "REVET_PGO_GENERATE and REVET_PGO_USE cannot be enabled simultaneously")
endif()
if(REVET_PGO_GENERATE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(revet_core PUBLIC -fprofile-instr-generate)
        target_link_options(revet_core PUBLIC -fprofile-instr-generate)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(revet_core PUBLIC -fprofile-generate)
        target_link_options(revet_core PUBLIC -fprofile-generate)
    endif()
elseif(NOT REVET_PGO_USE STREQUAL "")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(revet_core PUBLIC -fprofile-instr-use=${REVET_PGO_USE} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
        target_link_options(revet_core PUBLIC -fprofile-instr-use=${REVET_PGO_USE})
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(revet_core PUBLIC -fprofile-use=${REVET_PGO_USE} -fprofile-correction)
        target_link_options(revet_core PUBLIC -fprofile-use=${REVET_PGO_USE})
    endif()
endif()

option(REVET_HARDEN "Enable STL and compiler memory hardening" ON)
if(REVET_HARDEN)
    target_compile_options(revet_core PUBLIC
        -fstack-protector-strong -ftrivial-auto-var-init=pattern
        -Wshadow -Wnull-dereference -Wnon-virtual-dtor -Woverloaded-virtual -Wformat=2 -Werror=return-type)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_definitions(revet_core PUBLIC _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_definitions(revet_core PUBLIC _GLIBCXX_ASSERTIONS)
    endif()
    if(UNIX AND NOT APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_definitions(revet_core PUBLIC _FORTIFY_SOURCE=2)
    endif()
endif()

option(REVET_ASAN "Enable AddressSanitizer + UBSanitizer" OFF)
option(REVET_TSAN "Enable ThreadSanitizer" OFF)
if(REVET_ASAN AND REVET_TSAN)
    message(FATAL_ERROR "REVET_ASAN and REVET_TSAN cannot be enabled simultaneously")
endif()
if(REVET_ASAN)
    target_compile_options(revet_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
    target_link_options(revet_core PUBLIC -fsanitize=address,undefined)
endif()
if(REVET_TSAN)
    target_compile_options(revet_core PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(revet_core PUBLIC -fsanitize=thread)
endif()

# ── Tests ─────────────────────────────────────────────────────────────────────
include(CTest)
# Codegen: golden outputs for a fixture app plus bad-input cases (tests/codegen/run.cmake).
add_test(NAME codegen
    COMMAND ${CMAKE_COMMAND} -DTOOL=$<TARGET_FILE:revet_codegen_tool> -DFRAMEWORK=${CMAKE_CURRENT_SOURCE_DIR}
            -DWORK=${CMAKE_BINARY_DIR}/codegen_test -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/codegen/run.cmake)

# static/optimistic.ts: bun compiles it (static/optimistic.js, which tests/optimistic_test.js
# loads); node runs the functional test. Skipped when either tool is missing.
find_program(REVET_BUN bun HINTS $ENV{HOME}/.bun/bin)
find_program(REVET_NODE node)
if(REVET_BUN)
    add_test(NAME optimistic_ts_build
        COMMAND ${REVET_BUN} build --minify static/optimistic.ts --outfile static/optimistic.js
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    if(REVET_NODE)
        add_test(NAME optimistic_js COMMAND ${REVET_NODE} tests/optimistic_test.js WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        set_tests_properties(optimistic_js PROPERTIES DEPENDS optimistic_ts_build)
    endif()
endif()

# revet CLI end to end: --version, new --empty, add/remove (no network, no build).
add_test(NAME cli
    COMMAND ${CMAKE_COMMAND} -DREVET=$<TARGET_FILE:revet_cli> -DFRAMEWORK=${CMAKE_CURRENT_SOURCE_DIR}
            -DWORK=${CMAKE_BINARY_DIR}/cli_test -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli/run.cmake)
set_tests_properties(cli PROPERTIES TIMEOUT 120) # a step that wrongly starts `revet dev` must not hang the suite

# The app template end to end: revet new, build, serve, and check routes over HTTP (skips without conan).
add_test(NAME template_e2e
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/template/run.sh ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}
            ${CMAKE_BINARY_DIR}/template_e2e)
set_tests_properties(template_e2e PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77 LABELS slow)

# Known bugs outside the reach of a Catch2 test: each script prints "BUG:" while its bug exists, and
# that is what passes here. Once the bug is fixed the test fails: drop the PASS_REGULAR_EXPRESSION.
# (The Catch2 ones are tagged [repro][!shouldfail].)
add_test(NAME repro_ctrl_c COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/repro/ctrl_c.sh $<TARGET_FILE:revet_cli>
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/repro_ctrl_c)
foreach(case hyphen keyword)
    add_test(NAME repro_route_${case} COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/repro/route_names.sh
        $<TARGET_FILE:revet_codegen_tool> ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/repro_route_${case}
        ${CMAKE_CXX_COMPILER} ${case})
endforeach()
set_tests_properties(repro_ctrl_c repro_route_hyphen repro_route_keyword PROPERTIES PASS_REGULAR_EXPRESSION "BUG:" TIMEOUT 60)

# The engine behind the sqlite tests and benchmarks: -DREVET_SQLITE_ENGINE=sqlite|libsql|turso.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/sqlite_engine.cmake)
# The bundled SQLite goes to prebuilt/ with the other vendored libs, for app builds to link.
if(NOT REVET_SQLITE_PGO_GENERATE)
    revet_sqlite_bundled()
    add_dependencies(revet_core sqlite3_revet_static) # built whenever revet_core is (scripts/install_local.sh)
    install(TARGETS sqlite3_revet_static ARCHIVE DESTINATION lib)
    install(FILES ${REVET_SQLITE_BUNDLED_HEADER} DESTINATION include/sqlite3-revet)
endif()

find_package(Catch2 3 QUIET)
if(Catch2_FOUND)
    revet_sqlite_engine("")
    file(GLOB test_sources "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")

    # libpq is optional: without it the Postgres e2e test is not built.
    # Homebrew's libpq is keg-only, so it is not on the default search paths.
    find_library(REVET_TEST_PQ_LIB pq HINTS /opt/homebrew/opt/libpq/lib /opt/homebrew/lib/postgresql@17 /usr/local/opt/libpq/lib)
    find_path(REVET_TEST_PQ_INCLUDE libpq-fe.h
        HINTS /opt/homebrew/opt/libpq/include /opt/homebrew/include/postgresql@17 /usr/local/opt/libpq/include
        PATH_SUFFIXES postgresql)

    # models.hpp and queries.hpp for tests/models_fixture, generated at build time.
    set(models_proj ${CMAKE_BINARY_DIR}/models_fixture)
    file(GLOB_RECURSE models_fixture_files CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/models_fixture/*)
    file(GLOB codegen_templates CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/cmake/templates/*.tmpl)
    add_custom_command(
        OUTPUT ${models_proj}/build/generated/models.hpp ${models_proj}/build/generated/queries.hpp
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/tests/models_fixture ${models_proj}
        COMMAND revet_codegen_tool gen_json_models ${models_proj} ${CMAKE_CURRENT_SOURCE_DIR}
        COMMAND revet_codegen_tool gen_queries ${models_proj} ${CMAKE_CURRENT_SOURCE_DIR}
        DEPENDS revet_codegen_tool ${models_fixture_files} ${codegen_templates}
        VERBATIM)
    add_custom_target(models_fixture_generated
        DEPENDS ${models_proj}/build/generated/models.hpp ${models_proj}/build/generated/queries.hpp)

    foreach(test_src ${test_sources})
        get_filename_component(test_name ${test_src} NAME_WE)

        if((${test_name} STREQUAL "test_postgres_e2e" OR ${test_name} MATCHES "_postgres$") AND NOT (REVET_TEST_PQ_LIB AND REVET_TEST_PQ_INCLUDE))
            message(STATUS "libpq not found: skipping ${test_name}")
            continue()
        endif()

        add_executable(${test_name} ${test_src})
        if(${test_name} STREQUAL "test_postgres_e2e" OR ${test_name} MATCHES "_postgres$")
            target_compile_definitions(${test_name} PRIVATE REVET_DB_POSTGRES)
            target_include_directories(${test_name} PRIVATE ${REVET_TEST_PQ_INCLUDE})
            target_link_libraries(${test_name} PRIVATE ${REVET_TEST_PQ_LIB})
        endif()
        target_link_libraries(${test_name} PRIVATE revet_core Catch2::Catch2WithMain)
        if(${test_name} STREQUAL "test_cli" OR ${test_name} STREQUAL "test_repro_dev")
            target_link_libraries(${test_name} PRIVATE revet_cli_core)
        endif()
        if(${test_name} MATCHES "mail")
            # The test SMTP server speaks TLS (tests/smtp_sink.hpp).
            target_link_libraries(${test_name} PRIVATE OpenSSL::SSL)
        endif()
        if(${test_name} MATCHES "sqlite")
            target_compile_definitions(${test_name} PRIVATE REVET_DB_SQLITE)
            target_link_libraries(${test_name} PRIVATE revet_sqlite)
        endif()
        if(${test_name} STREQUAL "test_sqlite_models" OR ${test_name} STREQUAL "test_models_postgres")
            # These compile what the generator writes for tests/models_fixture.
            add_dependencies(${test_name} models_fixture_generated)
            target_include_directories(${test_name} PRIVATE ${models_proj}/build/generated)
        endif()
        add_test(NAME ${test_name} COMMAND ${test_name})
        if(${test_name} STREQUAL "test_postgres_e2e" OR ${test_name} MATCHES "_postgres$")
            # Catch2 exits 4 when every case skips (no REVET_TEST_PG_URL); CTest should report that as skipped.
            set_tests_properties(${test_name} PROPERTIES SKIP_RETURN_CODE 4)
            # They all drop and recreate the same tables in one database, so `ctest -j` must not overlap them.
            set_tests_properties(${test_name} PROPERTIES RESOURCE_LOCK revet_test_postgres)
        endif()
    endforeach()
endif()

# ── Benchmarks ────────────────────────────────────────────────────────────────
option(BUILD_BENCHMARKS "Build benchmark suites and revet_perf A/B runner" OFF)
if(BUILD_BENCHMARKS)
    revet_sqlite_engine("")
    add_executable(revet_perf ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/revet_perf.cpp)
    target_link_libraries(revet_perf PRIVATE revet_core revet_sqlite)
    target_compile_options(revet_perf PRIVATE -O3 -DNDEBUG -Wall -Wextra -Wpedantic)
    target_compile_definitions(revet_perf PRIVATE REVET_PERF_DEFAULT_DIR="${CMAKE_BINARY_DIR}/perf" REVET_DB_SQLITE)
    # Postgres cases run only with libpq here and REVET_TEST_PG_URL set at run time.
    if(REVET_TEST_PQ_LIB AND REVET_TEST_PQ_INCLUDE)
        target_compile_definitions(revet_perf PRIVATE REVET_DB_POSTGRES)
        target_include_directories(revet_perf SYSTEM PRIVATE ${REVET_TEST_PQ_INCLUDE})
        target_link_libraries(revet_perf PRIVATE ${REVET_TEST_PQ_LIB})
    endif()

    # Concurrent load, invariant checks and kill-and-reopen rounds against the linked engine
    # (scripts/sqlite_ab.sh builds and runs it once per engine).
    add_executable(sqlite_torture ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/sqlite_torture.cpp)
    target_link_libraries(sqlite_torture PRIVATE revet_core revet_sqlite)
    target_compile_options(sqlite_torture PRIVATE -O3 -DNDEBUG -Wall -Wextra -Wpedantic)
    target_compile_definitions(sqlite_torture PRIVATE REVET_DB_SQLITE)

    add_executable(multi_user_bench ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/multi_user_bench.cpp)
    target_link_libraries(multi_user_bench PRIVATE revet_core revet_sqlite)
    target_compile_options(multi_user_bench PRIVATE -O3 -DNDEBUG -Wall -Wextra -Wpedantic)
    target_compile_definitions(multi_user_bench PRIVATE REVET_DB_SQLITE)

    if(Catch2_FOUND)
        file(GLOB bench_sources "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/bench_*.cpp")
        foreach(bench_src ${bench_sources})
            get_filename_component(bench_name ${bench_src} NAME_WE)
            add_executable(${bench_name} ${bench_src})
            target_link_libraries(${bench_name} PRIVATE revet_core Catch2::Catch2WithMain)
            target_compile_options(${bench_name} PRIVATE -O3 -DNDEBUG)
        endforeach()
    endif()
endif()
