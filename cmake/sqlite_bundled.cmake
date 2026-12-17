# Bundled SQLite: the official 3.55.0 amalgamation (vendor/sqlite), built static. Included by
# sqlite_engine.cmake for engine "sqlite" unless REVET_SQLITE_SYSTEM is ON.
#
# Revet links this one SQLite everywhere rather than whatever a system provides: macOS's
# libsqlite3 used to be picked up silently, with Apple's defaults and an Apple page cache that
# made point reads ~1.9x slower. tests/test_sqlite_driver.cpp fails if a build links any other SQLite.
#
# Stock SQLite defaults and limits, plus FTS3/4/5, R*Tree, math, percentile, dbstat and column
# metadata; fast secure_delete and 500000 bound parameters. db::sqlite::Pool also logs the version
# it opened.
#
# Two changes to stock SQLite, both for write speed on macOS:
#  - revet_sqlite_fsync.h: "full" syncs use F_BARRIERFSYNC (see the header).
#  - A WAL frame (24-byte header + page) goes out in one pwrite instead of two. Upstream writes
#    the page before the header so a process killed between the calls never leaves a header in
#    front of a stale page; one write keeps that, as the kernel applies it whole.
# Clang builds use vendor/sqlite/sqlite3.profdata (profile-guided optimization, trained on
# Revet's SQLite test suites: scripts/sqlite_pgo.sh). Other compilers build without it.

set(REVET_SQLITE_VERSION 3550000)
set(REVET_SQLITE_VERSION_TEXT 3.55.0)
set(REVET_SQLITE_ZIP_SHA256 c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782)
option(REVET_SQLITE_PGO_GENERATE "Build the bundled SQLite instrumented, to retrain its profile" OFF)

function(revet_sqlite_bundled)
    if(TARGET sqlite3_revet)
        return()
    endif()
    set(vendor "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../vendor/sqlite")
    if(NOT DEFINED REVET_PREBUILT_DIR)
        get_filename_component(REVET_PREBUILT_DIR "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../prebuilt" ABSOLUTE)
    endif()

    # App builds link the copy the framework install built (prebuilt/).
    if(NOT REVET_BUILDING_FRAMEWORK AND NOT CMAKE_CROSSCOMPILING AND NOT REVET_SQLITE_PGO_GENERATE
       AND EXISTS "${REVET_PREBUILT_DIR}/lib/libsqlite3_revet.a"
       AND EXISTS "${REVET_PREBUILT_DIR}/include/sqlite3-revet/sqlite3.h")
        add_library(sqlite3_revet INTERFACE)
        target_include_directories(sqlite3_revet BEFORE INTERFACE "${REVET_PREBUILT_DIR}/include/sqlite3-revet")
        target_link_libraries(sqlite3_revet INTERFACE "${REVET_PREBUILT_DIR}/lib/libsqlite3_revet.a")
        if(NOT APPLE)
            target_link_libraries(sqlite3_revet INTERFACE m)
        endif()
        message(STATUS "SQLite: bundled ${REVET_SQLITE_VERSION} (prebuilt)")
        return()
    endif()

    enable_language(C)
    set(zip "${vendor}/sqlite-amalgamation-${REVET_SQLITE_VERSION}.zip")
    file(SHA256 "${zip}" got)
    if(NOT got STREQUAL REVET_SQLITE_ZIP_SHA256)
        message(FATAL_ERROR "${zip}: sha256 ${got}, expected ${REVET_SQLITE_ZIP_SHA256}")
    endif()
    set(out "${CMAKE_BINARY_DIR}/vendor/sqlite")
    set(extracted "${out}/sqlite-amalgamation-${REVET_SQLITE_VERSION}")
    if(NOT EXISTS "${extracted}/sqlite3.c" OR "${zip}" IS_NEWER_THAN "${extracted}/sqlite3.c")
        file(ARCHIVE_EXTRACT INPUT "${zip}" DESTINATION "${out}" PATTERNS "*/sqlite3.c" "*/sqlite3.h")
        file(TOUCH "${extracted}/sqlite3.c")
    endif()

    # The one-write WAL frame. The match is exact: a new SQLite release that changes this
    # function stops the build here rather than shipping unpatched.
    file(READ "${extracted}/sqlite3.c" src)
    set(old [==[    rc = walWriteToLog(p, pData, p->szPage, iOffset+sizeof(aFrame));
    if( rc ) return rc;
    rc = walWriteToLog(p, aFrame, sizeof(aFrame), iOffset);
  }
  return rc;]==])
    set(new [==[    /* Revet: header and page in one write, so they reach the file together. */
    u8 aBuf[WAL_FRAME_HDRSIZE + 65536];
    if( p->szPage<=65536 ){
      memcpy(aBuf, aFrame, sizeof(aFrame));
      memcpy(aBuf+sizeof(aFrame), pData, p->szPage);
      rc = walWriteToLog(p, aBuf, sizeof(aFrame)+p->szPage, iOffset);
    }else{
      rc = walWriteToLog(p, pData, p->szPage, iOffset+sizeof(aFrame));
      if( rc ) return rc;
      rc = walWriteToLog(p, aFrame, sizeof(aFrame), iOffset);
    }
  }
  return rc;]==])
    string(FIND "${src}" "${old}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "sqlite3.c: walWriteOneFrame no longer matches cmake/sqlite_bundled.cmake")
    endif()
    string(REPLACE "${old}" "${new}" src "${src}")
    file(WRITE "${out}/sqlite3.c.new" "${src}")
    file(COPY_FILE "${out}/sqlite3.c.new" "${out}/sqlite3.c" ONLY_IF_DIFFERENT)
    file(MAKE_DIRECTORY "${out}/include")
    file(COPY_FILE "${extracted}/sqlite3.h" "${out}/include/sqlite3.h" ONLY_IF_DIFFERENT)

    add_library(sqlite3_revet_static STATIC "${out}/sqlite3.c")
    set_target_properties(sqlite3_revet_static PROPERTIES OUTPUT_NAME sqlite3_revet C_CLANG_TIDY "")
    target_include_directories(sqlite3_revet_static BEFORE PUBLIC "$<BUILD_INTERFACE:${out}/include>")
    # Stock SQLite defaults (limits, ALTER TABLE, secure_delete, threading). Added: features apps use,
    # and options SQLite's own docs recommend for speed that change no results.
    target_compile_definitions(sqlite3_revet_static PRIVATE
        SQLITE_ENABLE_FTS3 SQLITE_ENABLE_FTS3_PARENTHESIS SQLITE_ENABLE_FTS4 SQLITE_ENABLE_FTS5
        SQLITE_ENABLE_RTREE SQLITE_ENABLE_MATH_FUNCTIONS SQLITE_ENABLE_PERCENTILE SQLITE_ENABLE_DBSTAT_VTAB
        SQLITE_ENABLE_COLUMN_METADATA
        # WAL checkpoints sync with F_FULLFSYNC (F_BARRIERFSYNC on Apple, revet_sqlite_fsync.h); commits
        # under synchronous=NORMAL do not sync.
        SQLITE_DEFAULT_CKPTFULLFSYNC=1 SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
        SQLITE_DEFAULT_MEMSTATUS=0 SQLITE_OMIT_DEPRECATED SQLITE_OMIT_SHARED_CACHE SQLITE_OMIT_LOAD_EXTENSION
        SQLITE_USE_ALLOCA
        # Revet's choices over stock: deleted content is overwritten where that costs no extra I/O
        # (secure_delete=FAST), and a statement may bind up to 500000 parameters (stock: 32766).
        SQLITE_FAST_SECURE_DELETE SQLITE_MAX_VARIABLE_NUMBER=500000
        HAVE_USLEEP=1 HAVE_LOCALTIME_R=1 HAVE_GMTIME_R=1)
    # Optimized even in Debug app builds: nobody debugs SQLite itself, and a slow one skews timings.
    target_compile_options(sqlite3_revet_static PRIVATE -O3 -w)
    if(APPLE)
        target_compile_options(sqlite3_revet_static PRIVATE -include "${vendor}/revet_sqlite_fsync.h")
    else()
        find_package(Threads REQUIRED)
        target_link_libraries(sqlite3_revet_static PUBLIC Threads::Threads m)
    endif()

    if(REVET_SQLITE_PGO_GENERATE)
        target_compile_options(sqlite3_revet_static PRIVATE -fprofile-instr-generate)
        target_link_options(sqlite3_revet_static INTERFACE -fprofile-instr-generate)
    elseif(CMAKE_C_COMPILER_ID MATCHES "Clang" AND EXISTS "${vendor}/sqlite3.profdata")
        # A profile from a newer LLVM than this compiler's is unreadable: then build without it.
        include(CheckCSourceCompiles)
        set(CMAKE_REQUIRED_FLAGS "-fprofile-instr-use=${vendor}/sqlite3.profdata")
        check_c_source_compiles("int main(void) { return 0; }" REVET_SQLITE_PGO_OK)
        unset(CMAKE_REQUIRED_FLAGS)
        if(REVET_SQLITE_PGO_OK)
            target_compile_options(sqlite3_revet_static PRIVATE "-fprofile-instr-use=${vendor}/sqlite3.profdata")
            set_property(SOURCE "${out}/sqlite3.c" APPEND PROPERTY OBJECT_DEPENDS "${vendor}/sqlite3.profdata")
        endif()
    endif()

    add_library(sqlite3_revet ALIAS sqlite3_revet_static)
    set(REVET_SQLITE_BUNDLED_HEADER "${out}/include/sqlite3.h" CACHE INTERNAL "")
    message(STATUS "SQLite: bundled ${REVET_SQLITE_VERSION} (built from vendor/sqlite)")
endfunction()
