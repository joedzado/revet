# Vendored third-party dependencies (see vendor/README.md for versions).
# Provides: ctre::ctre, simdjson::simdjson, libsodium::libsodium.
# Include after CMAKE_CXX_STANDARD is set. Requires a C toolchain for libsodium.

set(REVET_VENDOR_DIR "${CMAKE_CURRENT_LIST_DIR}/../vendor")

# CTRE 3.11.0 — header-only.
add_library(ctre_vendor INTERFACE)
target_include_directories(ctre_vendor SYSTEM INTERFACE "${REVET_VENDOR_DIR}/ctre/include")
add_library(ctre::ctre ALIAS ctre_vendor)

# App builds reuse the libs built once with the framework (<framework>/prebuilt, written by
# install.sh). Cross builds and the framework's own build compile them from source.
if(NOT DEFINED REVET_PREBUILT_DIR)
    get_filename_component(REVET_PREBUILT_DIR "${CMAKE_CURRENT_LIST_DIR}/../prebuilt" ABSOLUTE)
endif()
set(REVET_USE_PREBUILT OFF)
if(NOT REVET_BUILDING_FRAMEWORK AND NOT CMAKE_CROSSCOMPILING
   AND EXISTS "${REVET_PREBUILT_DIR}/lib/libsodium.a"
   AND EXISTS "${REVET_PREBUILT_DIR}/lib/libsimdjson_vendor.a")
    set(REVET_USE_PREBUILT ON)
endif()

if(REVET_USE_PREBUILT)
    add_library(simdjson_vendor INTERFACE)
    target_include_directories(simdjson_vendor SYSTEM INTERFACE "${REVET_VENDOR_DIR}/simdjson")
    target_link_libraries(simdjson_vendor INTERFACE "${REVET_PREBUILT_DIR}/lib/libsimdjson_vendor.a")
    add_library(simdjson::simdjson ALIAS simdjson_vendor)

    add_library(libsodium_vendor INTERFACE)
    target_include_directories(libsodium_vendor SYSTEM INTERFACE "${REVET_PREBUILT_DIR}/include")
    target_link_libraries(libsodium_vendor INTERFACE "${REVET_PREBUILT_DIR}/lib/libsodium.a")
    add_library(libsodium::libsodium ALIAS libsodium_vendor)
else()
    enable_language(C)  # libsodium's configure needs a C compiler
    # simdjson 5.1.1 — amalgamated single source.
    add_library(simdjson_vendor STATIC "${REVET_VENDOR_DIR}/simdjson/simdjson.cpp")
    target_include_directories(simdjson_vendor SYSTEM PUBLIC "${REVET_VENDOR_DIR}/simdjson")
    target_compile_features(simdjson_vendor PUBLIC cxx_std_17)
    add_library(simdjson::simdjson ALIAS simdjson_vendor)

    # libsodium 1.0.22 — official release tarball, built with its configure script.
    set(REVET_SODIUM_PREFIX "${CMAKE_BINARY_DIR}/vendor/libsodium")
    # libsodium's configure skips -O2 whenever CFLAGS is set, so pass -O3 explicitly.
    set(REVET_SODIUM_CFLAGS "-O3")
    set(REVET_SODIUM_LDFLAGS "")
    if(APPLE)
        execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE REVET_SDK_PATH OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(REVET_SODIUM_CFLAGS "-O3 -isysroot ${REVET_SDK_PATH}")
        set(REVET_SODIUM_LDFLAGS "-isysroot ${REVET_SDK_PATH}")
    endif()
    include(ExternalProject)
    ExternalProject_Add(libsodium_build
        URL "${REVET_VENDOR_DIR}/libsodium/libsodium-1.0.22.tar.gz"
        URL_HASH SHA256=adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349
        PREFIX "${REVET_SODIUM_PREFIX}"
        BUILD_IN_SOURCE TRUE
        CONFIGURE_COMMAND ./configure --prefix=${REVET_SODIUM_PREFIX} --disable-shared --enable-static CC=${CMAKE_C_COMPILER} "CFLAGS=${REVET_SODIUM_CFLAGS}" "LDFLAGS=${REVET_SODIUM_LDFLAGS}"
        BUILD_COMMAND make
        INSTALL_COMMAND make install
        BUILD_BYPRODUCTS "${REVET_SODIUM_PREFIX}/lib/libsodium.a"
    )
    add_library(libsodium_vendor INTERFACE)
    add_dependencies(libsodium_vendor libsodium_build)
    target_include_directories(libsodium_vendor SYSTEM INTERFACE "${REVET_SODIUM_PREFIX}/include")
    target_link_libraries(libsodium_vendor INTERFACE "${REVET_SODIUM_PREFIX}/lib/libsodium.a")
    add_library(libsodium::libsodium ALIAS libsodium_vendor)
endif()

# FTXUI 7.0.3 — terminal UI (used by the revet CLI). examples/ and doc/ are not vendored.
if(REVET_BUILDING_FRAMEWORK)
    set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${REVET_VENDOR_DIR}/ftxui" "${CMAKE_BINARY_DIR}/vendor/ftxui" EXCLUDE_FROM_ALL)
elseif(TARGET revet_core)
    # App builds inherit optional zlib-ng acceleration and ThinLTO from vendor.cmake.
    option(REVET_USE_ZLIB_NG "Use zlib-ng for HTTP gzip compression when available" ON)
    if(REVET_USE_ZLIB_NG AND NOT CMAKE_CROSSCOMPILING)
        find_path(ZLIBNG_INCLUDE_DIR zlib-ng.h HINTS /opt/homebrew/opt/zlib-ng/include /usr/local/opt/zlib-ng/include)
        find_library(ZLIBNG_LIB NAMES z-ng HINTS /opt/homebrew/opt/zlib-ng/lib /usr/local/opt/zlib-ng/lib)
        if(ZLIBNG_INCLUDE_DIR AND ZLIBNG_LIB)
            target_compile_definitions(revet_core INTERFACE REVET_HAS_ZLIB_NG=1)
            target_include_directories(revet_core SYSTEM INTERFACE ${ZLIBNG_INCLUDE_DIR})
            target_link_libraries(revet_core INTERFACE ${ZLIBNG_LIB})
        endif()
    endif()
    option(REVET_LTO "Enable ThinLTO for Release builds" OFF)
    if(REVET_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(revet_core INTERFACE -flto=thin)
            target_link_options(revet_core INTERFACE -flto=thin)
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(revet_core INTERFACE -flto)
            target_link_options(revet_core INTERFACE -flto)
        endif()
    endif()
    option(REVET_PGO_GENERATE "Instrument Release builds for Profile-Guided Optimization" OFF)
    set(REVET_PGO_USE "" CACHE FILEPATH "Path to merged PGO .profdata (Clang) or profile dir (GCC)")
    if(REVET_PGO_GENERATE AND NOT REVET_PGO_USE STREQUAL "")
        message(FATAL_ERROR "REVET_PGO_GENERATE and REVET_PGO_USE cannot be enabled simultaneously")
    endif()
    if(REVET_PGO_GENERATE AND CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(revet_core INTERFACE -fprofile-instr-generate)
        target_link_options(revet_core INTERFACE -fprofile-instr-generate)
    elseif(NOT REVET_PGO_USE STREQUAL "" AND CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(revet_core INTERFACE -fprofile-instr-use=${REVET_PGO_USE} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
        target_link_options(revet_core INTERFACE -fprofile-instr-use=${REVET_PGO_USE})
    endif()
    # Use a fast linker on Linux when available (macOS already uses Apple ld-prime).
    if(UNIX AND NOT APPLE)
        find_program(REVET_MOLD_EXE mold)
        find_program(REVET_LLD_EXE ld.lld)
        if(REVET_MOLD_EXE)
            target_link_options(revet_core INTERFACE -fuse-ld=mold)
        elseif(REVET_LLD_EXE)
            target_link_options(revet_core INTERFACE -fuse-ld=lld)
        endif()
    endif()
endif()
