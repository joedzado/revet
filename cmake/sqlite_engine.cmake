# The library behind db::sqlite. Each engine exports the sqlite3_* C API under the same
# symbol names, so one binary links exactly one of them:
#   sqlite  SQLite (default): the bundled build in cmake/sqlite_bundled.cmake, or with
#           -DREVET_SQLITE_SYSTEM=ON the system library
#   libsql  libSQL, a fork of SQLite
#   turso   Turso, a rewrite of SQLite
#
# The engine comes from revet.toml (`engine = "..."` on a sqlite resource).
# -DREVET_SQLITE_ENGINE=<name> overrides it for one build tree, so the same app or test
# can be built once per engine and compared.
#
# libsql and turso are not bundled (scripts/build_sqlite_engine.sh builds them).
# REVET_SQLITE_ENGINE_DIR (cache variable or environment) names a prefix holding lib/ and,
# for libsql, include/sqlite3.h; the default is ~/.revet/engines/<engine>. Turso's own
# header covers only part of the API, so turso builds compile against the system sqlite3.h.
# REVET_SQLITE_ENGINE_LINK adds libraries the engine itself needs.
#
# revet_sqlite_engine(<revet.toml path, or "">) sets REVET_SQLITE_ENGINE_NAME in the caller
# and creates the INTERFACE target revet_sqlite.
set(REVET_SQLITE_ENGINE "" CACHE STRING "SQLite engine: sqlite, libsql or turso (empty: revet.toml, else sqlite)")
set(REVET_SQLITE_ENGINE_DIR "" CACHE PATH "Prefix of the libsql or turso build (lib/, include/)")
set(REVET_SQLITE_ENGINE_LINK "" CACHE STRING "Extra libraries the SQLite engine needs")
set(REVET_SQLITE_ENGINES sqlite libsql turso)
option(REVET_SQLITE_SYSTEM "Engine sqlite: link the system libsqlite3 instead of the bundled build" OFF)
include(${CMAKE_CURRENT_LIST_DIR}/sqlite_bundled.cmake)

function(revet_sqlite_engine toml)
    if(TARGET revet_sqlite)
        return()
    endif()

    set(engine "${REVET_SQLITE_ENGINE}")
    if(NOT engine AND toml AND EXISTS "${toml}")
        # The first known value wins; gen_resources rejects unknown and mixed engines.
        file(STRINGS "${toml}" engine_lines REGEX "^[ \t]*engine[ \t]*=[ \t]*\"[a-z]+\"")
        foreach(line IN LISTS engine_lines)
            string(REGEX REPLACE "^[ \t]*engine[ \t]*=[ \t]*\"([a-z]+)\".*$" "\\1" value "${line}")
            if(value IN_LIST REVET_SQLITE_ENGINES)
                set(engine "${value}")
                break()
            endif()
        endforeach()
    endif()
    if(NOT engine)
        set(engine sqlite)
    endif()
    if(NOT engine IN_LIST REVET_SQLITE_ENGINES)
        message(FATAL_ERROR "Unknown SQLite engine '${engine}': use sqlite, libsql or turso")
    endif()

    add_library(revet_sqlite INTERFACE)
    target_compile_definitions(revet_sqlite INTERFACE REVET_SQLITE_ENGINE="${engine}")

    if(engine STREQUAL "sqlite" AND NOT REVET_SQLITE_SYSTEM)
        revet_sqlite_bundled()
        target_link_libraries(revet_sqlite INTERFACE sqlite3_revet)
        # db::sqlite::bundled_version(); tests/test_sqlite_driver.cpp checks the linked library is it.
        target_compile_definitions(revet_sqlite INTERFACE REVET_SQLITE_BUNDLED="${REVET_SQLITE_VERSION_TEXT}")
    elseif(engine STREQUAL "sqlite")
        message(WARNING "REVET_SQLITE_SYSTEM=ON: linking the system SQLite, with its own version, options and defaults")
        find_library(SQLITE3_LIB sqlite3)
        if(NOT SQLITE3_LIB)
            message(FATAL_ERROR "SQLite3 library not found. Install with: brew install sqlite3 (macOS) or apt-get install libsqlite3-dev (Linux)")
        endif()
        target_link_libraries(revet_sqlite INTERFACE ${SQLITE3_LIB})
    else()
        set(dir "${REVET_SQLITE_ENGINE_DIR}")
        if(NOT dir AND DEFINED ENV{REVET_SQLITE_ENGINE_DIR})
            set(dir "$ENV{REVET_SQLITE_ENGINE_DIR}")
        endif()
        if(NOT dir)
            set(dir "$ENV{HOME}/.revet/engines/${engine}")
        endif()
        if(engine STREQUAL "libsql")
            set(names libsql sqlite3)
        else()
            set(names turso_sqlite3)
        endif()
        # One cache entry per engine, so switching engines in a build tree looks again.
        find_library(REVET_SQLITE_LIB_${engine} NAMES ${names} PATHS "${dir}/lib" NO_DEFAULT_PATH)
        if(NOT REVET_SQLITE_LIB_${engine})
            message(FATAL_ERROR "SQLite engine '${engine}' not found under ${dir}/lib. Build it with "
                "scripts/build_sqlite_engine.sh ${engine} and set REVET_SQLITE_ENGINE_DIR; see docs/config.md.")
        endif()
        target_link_libraries(revet_sqlite INTERFACE ${REVET_SQLITE_LIB_${engine}})
        if(engine STREQUAL "libsql")
            # Ahead of the system header: libSQL's sqlite3.h declares its additions.
            if(NOT EXISTS "${dir}/include/sqlite3.h")
                message(FATAL_ERROR "SQLite engine 'libsql': ${dir}/include/sqlite3.h is missing")
            endif()
            target_include_directories(revet_sqlite BEFORE INTERFACE "${dir}/include")
        endif()
        if(engine STREQUAL "turso" AND APPLE AND REVET_SQLITE_LIB_${engine} MATCHES "\\.a$")
            target_link_libraries(revet_sqlite INTERFACE "-framework CoreFoundation" "-framework Security" iconv)
        endif()
    endif()
    if(REVET_SQLITE_ENGINE_LINK)
        target_link_libraries(revet_sqlite INTERFACE ${REVET_SQLITE_ENGINE_LINK})
    endif()

    message(STATUS "SQLite engine: ${engine}")
    set(REVET_SQLITE_ENGINE_NAME "${engine}" PARENT_SCOPE)
endfunction()
