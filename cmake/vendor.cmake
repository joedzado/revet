# Vendored third-party dependencies (see vendor/README.md for versions).
# Provides: sceptre::sceptre, ctre::ctre, simdjson::simdjson, libsodium::libsodium, and zlibng::zlibng (unless REVET_ZLIB_NG=OFF).
# Include after CMAKE_CXX_STANDARD is set. Requires a C toolchain for libsodium.

set(REVET_VENDOR_DIR "${CMAKE_CURRENT_LIST_DIR}/../vendor")

# sceptre — single-header C++23 compile-time regex engine.
add_library(sceptre_vendor INTERFACE)
target_include_directories(sceptre_vendor SYSTEM INTERFACE "${REVET_VENDOR_DIR}/sceptre/include")
add_library(sceptre::sceptre ALIAS sceptre_vendor)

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
# zlib-ng: HTTP gzip 1.6-2.8x faster than system zlib at the level Revet uses (revet_perf gzip_*).
option(REVET_ZLIB_NG "Build and use vendored zlib-ng for HTTP gzip" ON)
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

    # zlib-ng ships with prebuilt/ from framework installs that include it; older installs lack it.
    # The prebuilt librevet_core.a was compiled against it, so it is linked whatever REVET_ZLIB_NG says.
    if(EXISTS "${REVET_PREBUILT_DIR}/lib/libz-ng.a")
        add_library(zlibng_vendor INTERFACE)
        target_compile_definitions(zlibng_vendor INTERFACE REVET_HAS_ZLIB_NG=1)
        target_include_directories(zlibng_vendor SYSTEM INTERFACE "${REVET_PREBUILT_DIR}/include")
        target_link_libraries(zlibng_vendor INTERFACE "${REVET_PREBUILT_DIR}/lib/libz-ng.a")
        add_library(zlibng::zlibng ALIAS zlibng_vendor)
    endif()
else()
    enable_language(C)  # libsodium's configure needs a C compiler
    # simdjson 5.2.0 — amalgamated single source.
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
        if(CMAKE_OSX_SYSROOT)
            set(REVET_SDK_PATH "${CMAKE_OSX_SYSROOT}")
        else()
            execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE REVET_SDK_PATH OUTPUT_STRIP_TRAILING_WHITESPACE)
        endif()
        set(REVET_SODIUM_CFLAGS "-O3 -isysroot ${REVET_SDK_PATH}")
        set(REVET_SODIUM_LDFLAGS "-isysroot ${REVET_SDK_PATH}")
    endif()
    # Cross builds: configure cannot run a target program, so name the target and its archiver.
    set(REVET_SODIUM_CROSS "")
    if(CMAKE_CROSSCOMPILING)
        string(TOLOWER "${CMAKE_SYSTEM_NAME}" _REVET_SODIUM_OS)
        set(REVET_SODIUM_CROSS "--host=${CMAKE_SYSTEM_PROCESSOR}-${_REVET_SODIUM_OS}-gnu" "AR=${CMAKE_AR}" "RANLIB=${CMAKE_RANLIB}")
    endif()
    include(ProcessorCount)
    ProcessorCount(_REVET_NPROC)
    if(_REVET_NPROC EQUAL 0)
        set(_REVET_NPROC 4)
    endif()
    include(ExternalProject)
    ExternalProject_Add(libsodium_build
        URL "${REVET_VENDOR_DIR}/libsodium/libsodium-1.0.22.tar.gz"
        URL_HASH SHA256=adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349
        PREFIX "${REVET_SODIUM_PREFIX}"
        BUILD_IN_SOURCE TRUE
        CONFIGURE_COMMAND ./configure --prefix=${REVET_SODIUM_PREFIX} --disable-shared --enable-static ${REVET_SODIUM_CROSS} CC=${CMAKE_C_COMPILER} "CFLAGS=${REVET_SODIUM_CFLAGS}" "LDFLAGS=${REVET_SODIUM_LDFLAGS}"
        # make does not notice changed flags: after a re-configure it would re-pack the old objects.
        # That shipped an unoptimised libsodium (argon2 27x slow) for weeks. The build step runs only
        # when configure has, so cleaning first costs nothing in a tree that is up to date.
        BUILD_COMMAND make clean
        COMMAND make -j${_REVET_NPROC}
        INSTALL_COMMAND make install
        BUILD_BYPRODUCTS "${REVET_SODIUM_PREFIX}/lib/libsodium.a"
    )
    add_library(libsodium_vendor INTERFACE)
    add_dependencies(libsodium_vendor libsodium_build)
    target_include_directories(libsodium_vendor SYSTEM INTERFACE "${REVET_SODIUM_PREFIX}/include")
    target_link_libraries(libsodium_vendor INTERFACE "${REVET_SODIUM_PREFIX}/lib/libsodium.a")
    add_library(libsodium::libsodium ALIAS libsodium_vendor)

    # zlib-ng 2.3.3 — official release tarball, native API (zng_*), static, built with its CMake.
    if(REVET_ZLIB_NG)
        set(REVET_ZLIBNG_PREFIX "${CMAKE_BINARY_DIR}/vendor/zlib-ng")
        set(REVET_ZLIBNG_ARGS
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_INSTALL_PREFIX=${REVET_ZLIBNG_PREFIX}
            -DCMAKE_INSTALL_LIBDIR=lib
            -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
            -DCMAKE_POSITION_INDEPENDENT_CODE=ON
            -DZLIB_COMPAT=OFF
            -DBUILD_SHARED_LIBS=OFF
            -DBUILD_TESTING=OFF
            -DWITH_GTEST=OFF
            -DWITH_GZFILEOP=OFF)
        if(CMAKE_TOOLCHAIN_FILE)
            list(APPEND REVET_ZLIBNG_ARGS -DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE})
        endif()
        if(APPLE AND CMAKE_OSX_SYSROOT)
            list(APPEND REVET_ZLIBNG_ARGS -DCMAKE_OSX_SYSROOT=${CMAKE_OSX_SYSROOT})
        endif()
        ExternalProject_Add(zlibng_build
            URL "${REVET_VENDOR_DIR}/zlib-ng/zlib-ng-2.3.3.tar.gz"
            URL_HASH SHA256=f9c65aa9c852eb8255b636fd9f07ce1c406f061ec19a2e7d508b318ca0c907d1
            PREFIX "${REVET_ZLIBNG_PREFIX}"
            CMAKE_ARGS ${REVET_ZLIBNG_ARGS}
            BUILD_BYPRODUCTS "${REVET_ZLIBNG_PREFIX}/lib/libz-ng.a"
        )
        file(MAKE_DIRECTORY "${REVET_ZLIBNG_PREFIX}/include")
        add_library(zlibng_vendor INTERFACE)
        add_dependencies(zlibng_vendor zlibng_build)
        target_compile_definitions(zlibng_vendor INTERFACE REVET_HAS_ZLIB_NG=1)
        target_include_directories(zlibng_vendor SYSTEM INTERFACE "${REVET_ZLIBNG_PREFIX}/include")
        target_link_libraries(zlibng_vendor INTERFACE "${REVET_ZLIBNG_PREFIX}/lib/libz-ng.a")
        add_library(zlibng::zlibng ALIAS zlibng_vendor)
    endif()
endif()

# FTXUI 7.0.3 — terminal UI (used by the revet CLI). examples/ and doc/ are not vendored.
if(REVET_BUILDING_FRAMEWORK)
    set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${REVET_VENDOR_DIR}/ftxui" "${CMAKE_BINARY_DIR}/vendor/ftxui" EXCLUDE_FROM_ALL)
elseif(TARGET revet_core)
    # App builds: gzip via the vendored zlib-ng (prebuilt or compiled above).
    if(TARGET zlibng::zlibng)
        target_link_libraries(revet_core INTERFACE zlibng::zlibng)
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
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(revet_core INTERFACE -fprofile-instr-generate)
            target_link_options(revet_core INTERFACE -fprofile-instr-generate)
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(revet_core INTERFACE -fprofile-generate)
            target_link_options(revet_core INTERFACE -fprofile-generate)
        endif()
    elseif(NOT REVET_PGO_USE STREQUAL "" AND CMAKE_BUILD_TYPE STREQUAL "Release")
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(revet_core INTERFACE -fprofile-instr-use=${REVET_PGO_USE} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
            target_link_options(revet_core INTERFACE -fprofile-instr-use=${REVET_PGO_USE})
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(revet_core INTERFACE -fprofile-use=${REVET_PGO_USE} -fprofile-correction)
            target_link_options(revet_core INTERFACE -fprofile-use=${REVET_PGO_USE})
        endif()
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
