cmake_minimum_required(VERSION 3.20)
project({{name}} CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ── ccache (opt-in: -DREVET_CCACHE=ON) ────────────────────────────────────────
# Measured: a clean rebuild takes about half the time, but every edit-rebuild is ~0.3 s
# slower, so it is off by default.
option(REVET_CCACHE "Compile through ccache" OFF)
find_program(CCACHE_EXE NAMES ccache)
if(REVET_CCACHE AND CCACHE_EXE AND NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    # The sloppiness settings are what ccache needs to cache with a precompiled header.
    set(CMAKE_CXX_COMPILER_LAUNCHER ${CMAKE_COMMAND} -E env
        CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime ${CCACHE_EXE})
else()
    set(REVET_CCACHE OFF)
endif()

# ── Runtime Data Directory ────────────────────────────────────────────────────
file(MAKE_DIRECTORY ${CMAKE_SOURCE_DIR}/build/data)

# ── Framework location ────────────────────────────────────────────────────────
set(FRAMEWORK_DIR "{{framework_dir}}")
set(PROJ_DIR "${CMAKE_SOURCE_DIR}")

# ── Framework core library ────────────────────────────────────────────────────
add_library(revet_core INTERFACE)
target_include_directories(revet_core INTERFACE ${FRAMEWORK_DIR}/include)
target_compile_options(revet_core INTERFACE -Wall -Wextra -Wpedantic)

# Opt-in strict mode: treat warnings as errors. Off by default so a stray
# warning in user code doesn't break the build for newcomers. Enable with
# `cmake -DREVET_STRICT=ON ...` or in CI.
option(REVET_STRICT "Treat warnings as errors" OFF)
if(REVET_STRICT)
    target_compile_options(revet_core INTERFACE -Werror)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(revet_core INTERFACE -fno-omit-frame-pointer)
endif()

option(REVET_HARDEN "Enable STL and compiler memory hardening" ON)
if(REVET_HARDEN)
    target_compile_options(revet_core INTERFACE
        -fstack-protector-strong -ftrivial-auto-var-init=pattern
        -Wshadow -Wnull-dereference -Wnon-virtual-dtor -Woverloaded-virtual -Wformat=2 -Werror=return-type)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_definitions(revet_core INTERFACE _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_definitions(revet_core INTERFACE _GLIBCXX_ASSERTIONS)
    endif()
    if(UNIX AND NOT APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_definitions(revet_core INTERFACE _FORTIFY_SOURCE=2)
    endif()
endif()

option(REVET_ASAN "Enable AddressSanitizer + UBSanitizer" OFF)
option(REVET_TSAN "Enable ThreadSanitizer" OFF)
option(REVET_FUZZ "Build LibFuzzer targets from tests/fuzz/*.cpp" OFF)
if(REVET_ASAN AND REVET_TSAN)
    message(FATAL_ERROR "REVET_ASAN and REVET_TSAN cannot be enabled simultaneously")
endif()
if(REVET_ASAN)
    target_compile_options(revet_core INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
    target_link_options(revet_core INTERFACE -fsanitize=address,undefined)
endif()
if(REVET_TSAN)
    target_compile_options(revet_core INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(revet_core INTERFACE -fsanitize=thread)
endif()

# ── Database Configuration ────────────────────────────────────────────────────
# Parse revet.toml to detect database usage
set(REVET_DB_BACKENDS "")
if(EXISTS ${CMAKE_SOURCE_DIR}/revet.toml)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/revet.toml")
    file(READ ${CMAKE_SOURCE_DIR}/revet.toml TOML_CONTENT)
    if(TOML_CONTENT MATCHES "(^|\n)[ \t]*type[ \t]*=[ \t]*\"sqlite\"")
        list(APPEND REVET_DB_BACKENDS "sqlite")
    endif()
    if(TOML_CONTENT MATCHES "(^|\n)[ \t]*type[ \t]*=[ \t]*\"postgres\"")
        list(APPEND REVET_DB_BACKENDS "postgres")
    endif()
endif()

# Configure compile definitions and libraries
if("sqlite" IN_LIST REVET_DB_BACKENDS)
    # sqlite, libsql or turso: `engine` in revet.toml, or -DREVET_SQLITE_ENGINE=<name>.
    include(${FRAMEWORK_DIR}/cmake/sqlite_engine.cmake)
    revet_sqlite_engine(${CMAKE_SOURCE_DIR}/revet.toml)
    target_compile_definitions(revet_core INTERFACE REVET_DB_SQLITE)
    target_link_libraries(revet_core INTERFACE revet_sqlite)
endif()

if("postgres" IN_LIST REVET_DB_BACKENDS)
    target_compile_definitions(revet_core INTERFACE REVET_DB_POSTGRES)
    # Homebrew's libpq is keg-only, so it is not on the default search paths.
    find_library(POSTGRES_LIB pq HINTS /opt/homebrew/opt/libpq/lib /usr/local/opt/libpq/lib)
    find_path(POSTGRES_INCLUDE libpq-fe.h
        HINTS /opt/homebrew/opt/libpq/include /usr/local/opt/libpq/include
        PATH_SUFFIXES postgresql)
    if(POSTGRES_LIB AND POSTGRES_INCLUDE)
        target_link_libraries(revet_core INTERFACE ${POSTGRES_LIB})
        target_include_directories(revet_core INTERFACE ${POSTGRES_INCLUDE})
    else()
        message(FATAL_ERROR "PostgreSQL client library not found")
    endif()
endif()

# ── External Dependencies (generated from revet.toml [build.dependencies]) ──
# Note: Dependency linking happens after include(dependencies.cmake) in the site block below

# ── Deps: vendored (libsodium, simdjson, ctre) + system/Conan (curl) ─────────
include(${FRAMEWORK_DIR}/cmake/vendor.cmake)
# Conan installs Release packages; map Debug/RelWithDebInfo cmake builds to use them too
set(CMAKE_MAP_IMPORTED_CONFIG_DEBUG Release)
set(CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release)
# build/conan for host builds, build/<target>/conan for cross builds.
list(APPEND CMAKE_PREFIX_PATH "${CMAKE_BINARY_DIR}/conan")
find_package(CURL QUIET CONFIG)
if(NOT CURL_FOUND)
    find_package(CURL REQUIRED)
endif()
find_package(OpenSSL QUIET CONFIG)
if(NOT OpenSSL_FOUND)
    find_package(OpenSSL REQUIRED)
endif()
# zlib (websocket permessage-deflate) arrives through CURL::libcurl.
target_link_libraries(revet_core INTERFACE
    libsodium::libsodium CURL::libcurl simdjson::simdjson sceptre::sceptre OpenSSL::Crypto)
# Conan hides the headers of zlib, a dependency of libcurl, and a cross build has no system <zlib.h>.
if(CMAKE_CROSSCOMPILING AND EXISTS "${zlib_PACKAGE_FOLDER_RELEASE}/include/zlib.h")
    target_include_directories(revet_core SYSTEM INTERFACE "${zlib_PACKAGE_FOLDER_RELEASE}/include")
endif()

find_package(Threads REQUIRED)

# ── Codegen & Build ──────────────────────────────────────────────────────────
if(EXISTS ${CMAKE_SOURCE_DIR}/app)
    # Codegen output is target-independent; cross builds (build/<target>) share it.
    set(GEN_DIR ${CMAKE_SOURCE_DIR}/build/generated)
    file(MAKE_DIRECTORY ${GEN_DIR})

    # Codegen tool (C++). Normally prebuilt with the framework (<framework>/prebuilt/bin).
    # Without that (framework used from a source checkout) it is compiled once here, at
    # configure time, and again only when a codegen source is newer than the binary.
    set(REVET_CODEGEN_BIN ${FRAMEWORK_DIR}/prebuilt/bin/revet_codegen_tool)
    if(NOT EXISTS ${REVET_CODEGEN_BIN})
        file(GLOB CODEGEN_SOURCES CONFIGURE_DEPENDS
            ${FRAMEWORK_DIR}/cmake/codegen/*.cpp ${FRAMEWORK_DIR}/cmake/codegen/*.hpp)
        set(REVET_CODEGEN_BIN ${CMAKE_BINARY_DIR}/tools/revet_codegen_tool)
        set(_codegen_stale OFF)
        foreach(_src ${CODEGEN_SOURCES})
            if(${_src} IS_NEWER_THAN ${REVET_CODEGEN_BIN})
                set(_codegen_stale ON)
            endif()
        endforeach()
        if(_codegen_stale)
            message(STATUS "Building revet_codegen_tool (no prebuilt tool in ${FRAMEWORK_DIR}/prebuilt)")
            file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/tools)
            # The tool runs on the build host, so a cross build compiles it with a host compiler.
            set(_codegen_cxx ${CMAKE_CXX_COMPILER})
            set(_sysroot_args "")
            if(CMAKE_CROSSCOMPILING)
                if(CMAKE_HOST_APPLE)
                    set(_codegen_cxx /usr/bin/clang++)
                else()
                    find_program(_codegen_cxx NAMES c++ clang++ g++ NO_CMAKE_FIND_ROOT_PATH REQUIRED)
                endif()
            endif()
            # Apple clang needs the SDK passed explicitly when run outside the generator.
            if(CMAKE_HOST_APPLE)
                if(CMAKE_CROSSCOMPILING OR NOT CMAKE_OSX_SYSROOT)
                    execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE _host_sdk
                                    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
                else()
                    set(_host_sdk ${CMAKE_OSX_SYSROOT})
                endif()
                if(_host_sdk)
                    set(_sysroot_args -isysroot ${_host_sdk})
                endif()
            endif()
            set(_codegen_cpp ${CODEGEN_SOURCES})
            list(FILTER _codegen_cpp INCLUDE REGEX "\\.cpp$")
            execute_process(COMMAND ${_codegen_cxx} ${_sysroot_args} -std=c++23 -O2 -I${FRAMEWORK_DIR}/vendor/ctre/include ${_codegen_cpp} -o ${REVET_CODEGEN_BIN}
                            RESULT_VARIABLE _codegen_build_rc)
            if(NOT _codegen_build_rc EQUAL 0)
                message(FATAL_ERROR "revet_codegen_tool failed to build (${_codegen_build_rc})")
            endif()
        endif()
    endif()

    # Scoped codegen dependency globs (computed once so single-file edits don't rerun all 14 generators)
    file(GLOB_RECURSE _DEPS_ALL CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/**"
        "${CMAKE_SOURCE_DIR}/models/**"
        "${CMAKE_SOURCE_DIR}/types/**"
        "${CMAKE_SOURCE_DIR}/revet.toml"
    )
    file(GLOB_RECURSE _DEPS_MODELS CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/models/**"
        "${CMAKE_SOURCE_DIR}/types/**"
        "${CMAKE_SOURCE_DIR}/app/apis/**"
    )
    file(GLOB_RECURSE _DEPS_STYLES CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/styles/**"
    )
    file(GLOB_RECURSE _DEPS_QUERIES CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/queries/**"
        "${CMAKE_SOURCE_DIR}/models/**"
    )
    file(GLOB_RECURSE _DEPS_LOCALE CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/locale/**"
    )
    file(GLOB_RECURSE _DEPS_STATES CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/states/**"
        "${CMAKE_SOURCE_DIR}/app/routes/**"
        "${CMAKE_SOURCE_DIR}/app/layouts/**"
        "${CMAKE_SOURCE_DIR}/models/**"
    )
    file(GLOB_RECURSE _DEPS_FORMS CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/forms/**"
    )
    file(GLOB_RECURSE _DEPS_COMPONENTS CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/components/**"
        "${CMAKE_SOURCE_DIR}/app/layouts/**"
        "${CMAKE_SOURCE_DIR}/models/**"
        "${CMAKE_SOURCE_DIR}/types/**"
    )
    file(GLOB_RECURSE _DEPS_TOGGLES CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/states/**"
    )
    file(GLOB_RECURSE _DEPS_APIS CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/apis/**"
    )
    file(GLOB_RECURSE _DEPS_ROUTES CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/routes/**"
        "${CMAKE_SOURCE_DIR}/app/scripts/**"
        "${CMAKE_SOURCE_DIR}/app/states/**"
        "${CMAKE_SOURCE_DIR}/models/**"
        "${CMAKE_SOURCE_DIR}/types/**"
        "${CMAKE_SOURCE_DIR}/app/apis/**"
        "${CMAKE_SOURCE_DIR}/revet.toml"
    )
    set(_DEPS_TOML "${CMAKE_SOURCE_DIR}/revet.toml")

    function(add_codegen NAME GENERATOR OUTPUTS)
        set(_extra_deps ${ARGN})
        if(NOT _extra_deps)
            set(_extra_deps ${_DEPS_ALL})
        endif()
        add_custom_command(
            OUTPUT ${OUTPUTS}
            COMMAND ${REVET_CODEGEN_BIN} ${GENERATOR} ${CMAKE_SOURCE_DIR} ${FRAMEWORK_DIR}
            DEPENDS ${REVET_CODEGEN_BIN} ${_extra_deps}
            COMMENT "Running codegen: ${NAME}"
            VERBATIM
        )
    endfunction()

    add_codegen(JsonModels gen_json_models "${GEN_DIR}/models.hpp" ${_DEPS_MODELS} ${_DEPS_TOML})
    add_codegen(States    gen_states    "${GEN_DIR}/states.hpp" ${_DEPS_STATES} ${_DEPS_TOML})
    add_codegen(Forms     gen_forms     "${GEN_DIR}/forms.hpp" ${_DEPS_FORMS} ${_DEPS_TOML})
    add_codegen(Components gen_components "${GEN_DIR}/components.hpp" ${_DEPS_COMPONENTS} ${_DEPS_TOML})
    add_codegen(Routes    gen_routes    "${GEN_DIR}/routes.cpp;${GEN_DIR}/routes.hpp;${GEN_DIR}/scripts.hpp" ${_DEPS_ROUTES})
    add_codegen(Resources gen_resources "${GEN_DIR}/resources.hpp;${GEN_DIR}/db_backends.cmake" ${_DEPS_TOML})
    add_codegen(Queries   gen_queries   "${GEN_DIR}/queries.hpp" ${_DEPS_QUERIES} ${_DEPS_TOML})
    add_codegen(API       gen_api       "${GEN_DIR}/apis.hpp" ${_DEPS_APIS} ${_DEPS_TOML})
    add_codegen(Styles    gen_styles    "${GEN_DIR}/styles.hpp" ${_DEPS_STYLES} ${_DEPS_TOML})
    add_codegen(Toggles   gen_toggles   "${GEN_DIR}/toggles.hpp" ${_DEPS_TOGGLES} ${_DEPS_TOML})
    add_codegen(Uploads   gen_uploads   "${GEN_DIR}/uploads.hpp" ${_DEPS_TOML})
    add_codegen(Server    gen_server    "${GEN_DIR}/server.hpp" ${_DEPS_TOML})
    add_codegen(Dependencies gen_dependencies "${GEN_DIR}/dependencies.cmake" ${_DEPS_TOML})

    # I18n — always runs; produces empty namespace if no locale/strings.csv
    add_codegen(I18n gen_i18n "${GEN_DIR}/i18n.hpp" ${_DEPS_LOCALE} ${_DEPS_TOML})

    set(GENERATED_SOURCES
        ${GEN_DIR}/models.hpp
        ${GEN_DIR}/states.hpp
        ${GEN_DIR}/forms.hpp
        ${GEN_DIR}/components.hpp
        ${GEN_DIR}/routes.cpp
        ${GEN_DIR}/routes.hpp
        ${GEN_DIR}/resources.hpp
        ${GEN_DIR}/queries.hpp
        ${GEN_DIR}/apis.hpp
        ${GEN_DIR}/styles.hpp
        ${GEN_DIR}/toggles.hpp
        ${GEN_DIR}/uploads.hpp
        ${GEN_DIR}/server.hpp
        ${GEN_DIR}/dependencies.cmake
        ${GEN_DIR}/i18n.hpp
    )
    add_custom_target(_revet_codegen DEPENDS ${GENERATED_SOURCES})

    # Generate at configure time: Conan files from `revet build` must already exist for find_package.
    execute_process(COMMAND ${REVET_CODEGEN_BIN} gen_dependencies ${CMAKE_SOURCE_DIR} ${FRAMEWORK_DIR}
                    RESULT_VARIABLE _gen_deps_rc)
    if(NOT _gen_deps_rc EQUAL 0)
        message(FATAL_ERROR "gen_dependencies failed (${_gen_deps_rc})")
    endif()
    include(${GEN_DIR}/dependencies.cmake)

    # Every .cpp in src/ is compiled, plus components and layouts. src/main.cpp is optional:
    # without it the framework's default entry point is used.
    file(GLOB component_sources CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_SOURCE_DIR}/app/components/*.cpp"
        "${CMAKE_SOURCE_DIR}/app/layouts/*.cpp"
    )
    if(EXISTS ${CMAKE_SOURCE_DIR}/src/main.cpp)
        set(app_main "")
    else()
        set(app_main ${FRAMEWORK_DIR}/src/app/main.cpp)
    endif()

    file(GLOB site_init_sources CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/app/routes/site_init.cpp"
    )

    # Framework implementation (src/*.cpp): prebuilt with the framework when available,
    # otherwise compiled into the app.
    set(framework_impl_sources "")
    set(framework_impl_lib ${FRAMEWORK_DIR}/prebuilt/lib/librevet_core.a)
    if(CMAKE_CROSSCOMPILING OR REVET_ASAN OR REVET_TSAN OR NOT EXISTS ${framework_impl_lib})
        set(framework_impl_lib "")
        file(GLOB framework_impl_sources "${FRAMEWORK_DIR}/src/*.cpp")
        list(FILTER framework_impl_sources EXCLUDE REGEX "/main\\.cpp$")
    endif()

    add_executable(revet
        ${app_main}
        ${site_init_sources}
        ${GEN_DIR}/routes.cpp
        ${component_sources}
        ${GENERATED_SOURCES}
        ${framework_impl_sources}
    )
    # revet.toml `binary` sets the file name. The cmake target stays `revet`.
    set_target_properties(revet PROPERTIES OUTPUT_NAME "{{binary}}")
    target_include_directories(revet PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/app/routes ${GEN_DIR})
    target_link_libraries(revet PRIVATE revet_core ${framework_impl_lib})
    # web.hpp is about a second of parsing in every translation unit. (Adding upload.hpp,
    # htmx.hpp, db.hpp and <format> was measured and did not help.)
    target_precompile_headers(revet PRIVATE <revet/web.hpp>)
    # Framework sources compiled into the app (cross/sanitizer builds) are self-contained and must not get
    # the app PCH: reactor.cpp defines what web.hpp declares, and compression.cpp's zlib-ng.h clashes with
    # the <zlib.h> inside it.
    if(framework_impl_sources)
        set_source_files_properties(${framework_impl_sources} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
    endif()
    if(REVET_CCACHE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(revet PRIVATE -Xclang -fno-pch-timestamp)
    endif()
    target_compile_options(revet PRIVATE
        $<$<CXX_COMPILER_ID:GNU>:-Wno-attributes>
        $<$<NOT:$<CXX_COMPILER_ID:GNU>>:-Wno-unknown-attributes>)
    if(APPLE)
        target_link_options(revet PRIVATE -Wl,-dead_strip)
    elseif(UNIX)
        target_compile_options(revet PRIVATE -ffunction-sections -fdata-sections)
        target_link_options(revet PRIVATE -Wl,--gc-sections)
    endif()
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            # ThinLTO with a cache: an edit re-optimizes only the modules it touched.
            target_compile_options(revet PRIVATE -flto=thin)
            target_link_options(revet PRIVATE -flto=thin -Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/lto-cache)
        else()
            target_compile_options(revet PRIVATE -flto)
            target_link_options(revet PRIVATE -flto)
        endif()
    endif()

    target_link_libraries(revet PRIVATE Threads::Threads)

    if("sqlite" IN_LIST REVET_DB_BACKENDS)
        target_compile_definitions(revet PRIVATE REVET_DB_SQLITE)
        target_link_libraries(revet PRIVATE revet_sqlite)
    endif()
endif()

# ── Tests (optional) ──────────────────────────────────────────────────────────
find_package(Catch2 3 QUIET)
if(Catch2_FOUND)
    include(CTest)
    # Match the app: prebuilt librevet_core.a when present, else compile framework src/*.cpp once.
    set(_test_fw_lib ${FRAMEWORK_DIR}/prebuilt/lib/librevet_core.a)
    if(CMAKE_CROSSCOMPILING OR REVET_ASAN OR REVET_TSAN OR NOT EXISTS ${_test_fw_lib})
        file(GLOB _test_fw_sources "${FRAMEWORK_DIR}/src/*.cpp")
        list(FILTER _test_fw_sources EXCLUDE REGEX "/main\\.cpp$")
        add_library(_revet_test_fw OBJECT ${_test_fw_sources})
        target_link_libraries(_revet_test_fw PUBLIC revet_core)
        set(_test_fw_lib _revet_test_fw)
    endif()
    # App code in src/ (minus main.cpp) as a static library: a test pulls in only the objects it uses.
    file(GLOB _test_app_sources CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.cpp")
    list(FILTER _test_app_sources EXCLUDE REGEX "/main\\.cpp$")
    set(_test_app_lib "")
    if(_test_app_sources)
        add_library(_revet_test_app STATIC ${_test_app_sources})
        if(TARGET _revet_codegen)
            add_dependencies(_revet_test_app _revet_codegen)
        endif()
        target_include_directories(_revet_test_app PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/app/routes ${GEN_DIR})
        target_compile_options(_revet_test_app PRIVATE
            $<$<CXX_COMPILER_ID:GNU>:-Wno-attributes>
            $<$<NOT:$<CXX_COMPILER_ID:GNU>>:-Wno-unknown-attributes>)
        target_link_libraries(_revet_test_app PUBLIC revet_core)
        if("sqlite" IN_LIST REVET_DB_BACKENDS)
            target_compile_definitions(_revet_test_app PRIVATE REVET_DB_SQLITE)
            target_link_libraries(_revet_test_app PUBLIC revet_sqlite)
        endif()
        set(_test_app_lib _revet_test_app)
    endif()
    file(GLOB test_sources CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/*.cpp")
    foreach(test_src ${test_sources})
        get_filename_component(test_name ${test_src} NAME_WE)
        add_executable(${test_name} ${test_src})
        if(TARGET _revet_codegen)
            add_dependencies(${test_name} _revet_codegen)
        endif()
        target_include_directories(${test_name} PRIVATE ${CMAKE_SOURCE_DIR}/src ${GEN_DIR})
        target_link_libraries(${test_name} PRIVATE revet_core Catch2::Catch2WithMain ${_test_app_lib} ${_test_fw_lib} Threads::Threads)
        if(APPLE)
            target_link_options(${test_name} PRIVATE -Wl,-dead_strip)
        elseif(UNIX)
            target_link_options(${test_name} PRIVATE -Wl,--gc-sections)
        endif()
        if("sqlite" IN_LIST REVET_DB_BACKENDS)
            target_compile_definitions(${test_name} PRIVATE REVET_DB_SQLITE)
            target_link_libraries(${test_name} PRIVATE revet_sqlite)
        endif()
        add_test(NAME ${test_name} COMMAND ${test_name})
    endforeach()
endif()


# ── Fuzzers (opt-in: -DREVET_FUZZ=ON with Clang) ─────────────────────────────
if(REVET_FUZZ AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    file(GLOB fuzz_sources CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/fuzz/*.cpp")
    if(fuzz_sources)
        file(GLOB _fuzz_fw_sources "${FRAMEWORK_DIR}/src/*.cpp")
        list(FILTER _fuzz_fw_sources EXCLUDE REGEX "/main\\.cpp$")
        add_library(_revet_fuzz_fw OBJECT ${_fuzz_fw_sources})
        target_link_libraries(_revet_fuzz_fw PUBLIC revet_core)
        target_compile_options(_revet_fuzz_fw PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
        foreach(fuzz_src ${fuzz_sources})
            get_filename_component(fuzz_name ${fuzz_src} NAME_WE)
            add_executable(${fuzz_name} ${fuzz_src})
            if(TARGET _revet_codegen)
                add_dependencies(${fuzz_name} _revet_codegen)
            endif()
            target_include_directories(${fuzz_name} PRIVATE ${CMAKE_SOURCE_DIR}/src ${GEN_DIR})
            target_link_libraries(${fuzz_name} PRIVATE revet_core _revet_fuzz_fw Threads::Threads)
            target_compile_options(${fuzz_name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
            target_link_options(${fuzz_name} PRIVATE -fsanitize=fuzzer,address,undefined)
            if("sqlite" IN_LIST REVET_DB_BACKENDS)
                target_compile_definitions(${fuzz_name} PRIVATE REVET_DB_SQLITE)
                target_link_libraries(${fuzz_name} PRIVATE revet_sqlite)
            endif()
        endforeach()
    endif()
endif()
