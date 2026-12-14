#!/bin/bash
# Fetches and builds an alternative SQLite engine for db::sqlite (see docs/config.md):
#   scripts/build_sqlite_engine.sh libsql|turso [prefix]
# The prefix (default ~/.revet/engines/<engine>) gets lib/ and, for libsql, include/sqlite3.h,
# which is what cmake/sqlite_engine.cmake looks for. Nothing outside the prefix and the
# source cache is written.
#   REVET_ENGINE_SRC   source cache, default ~/.cache/revet/engines
#   REVET_ENGINE_REF   branch or tag to fetch, default the repository's default branch
#   REVET_ENGINE_JOBS  build jobs, default all cores
set -euo pipefail

ENGINE="${1:-}"
case "$ENGINE" in libsql|turso) ;; *) echo "usage: $0 libsql|turso [prefix]" >&2; exit 2 ;; esac
PREFIX="${2:-$HOME/.revet/engines/$ENGINE}"
SRC_ROOT="${REVET_ENGINE_SRC:-$HOME/.cache/revet/engines}"
SRC="$SRC_ROOT/$ENGINE"
JOBS="${REVET_ENGINE_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
# macOS: Apple's clang unless CC says otherwise, as scripts/install_local.sh does.
if [ "$(uname -s)" = Darwin ]; then
    export CC="${CC:-/usr/bin/clang}" CXX="${CXX:-/usr/bin/clang++}"
fi
CC="${CC:-cc}"

if [ ! -d "$SRC" ]; then
    mkdir -p "$SRC_ROOT"
    git clone --quiet --depth 1 ${REVET_ENGINE_REF:+--branch "$REVET_ENGINE_REF"} \
        "https://github.com/tursodatabase/$ENGINE.git" "$SRC"
fi
mkdir -p "$PREFIX/lib"

if [ "$ENGINE" = libsql ]; then
    # The amalgamation libSQL ships for its own bindings, with their feature flags.
    BUNDLED="$SRC/libsql-ffi/bundled/src"
    OBJ="$(mktemp -d)"
    trap 'rm -rf "$OBJ"' EXIT
    "$CC" -c -O2 -DNDEBUG -fPIC -std=c11 \
        -DSQLITE_CORE -DSQLITE_THREADSAFE=1 -DSQLITE_USE_URI -DHAVE_USLEEP=1 \
        -DSQLITE_ENABLE_COLUMN_METADATA -DSQLITE_ENABLE_DBSTAT_VTAB -DSQLITE_ENABLE_FTS3 \
        -DSQLITE_ENABLE_FTS3_PARENTHESIS -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_JSON1 \
        -DSQLITE_ENABLE_RTREE -DSQLITE_ENABLE_STAT4 \
        "$BUNDLED/sqlite3.c" -o "$OBJ/sqlite3.o"
    rm -f "$PREFIX/lib/liblibsql.a"
    ar rcs "$PREFIX/lib/liblibsql.a" "$OBJ/sqlite3.o"
    mkdir -p "$PREFIX/include"
    cp "$BUNDLED/sqlite3.h" "$PREFIX/include/sqlite3.h"
else
    command -v cargo >/dev/null 2>&1 || { echo "cargo is required to build turso" >&2; exit 1; }
    (cd "$SRC" && cargo build --release -p turso_sqlite3 -j "$JOBS")
    # Only the library: Turso's own sqlite3.h covers part of the API, so apps compile
    # against the system header.
    cp "$SRC/target/release/libturso_sqlite3.a" "$PREFIX/lib/libturso_sqlite3.a"
fi

git -C "$SRC" rev-parse HEAD > "$PREFIX/.commit"
echo "$ENGINE $(cut -c1-12 "$PREFIX/.commit") installed to $PREFIX"
