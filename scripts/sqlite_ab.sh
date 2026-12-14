#!/bin/bash
# Builds the sqlite tests and the torture benchmark once per engine, runs them and prints
# the results side by side:
#   scripts/sqlite_ab.sh [engine ...]     default: sqlite, plus libsql and turso when built
# Build an engine first with scripts/build_sqlite_engine.sh.
#   REVET_ENGINES_DIR  where the engines live, default ~/.revet/engines
#   TORTURE_ARGS       passed to sqlite_torture, e.g. "--seconds 30 --threads 16"
#   AB_JOBS            build jobs, default all cores
# Each engine gets its own build tree, build/ab-<engine>. Exit status is 1 when any test
# or torture check fails.
set -uo pipefail

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ENGINES_DIR="${REVET_ENGINES_DIR:-$HOME/.revet/engines}"
JOBS="${AB_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
cd "$SRC_DIR" || exit 1

ENGINES=("$@")
if [ ${#ENGINES[@]} -eq 0 ]; then
    ENGINES=(sqlite)
    for e in libsql turso; do
        [ -d "$ENGINES_DIR/$e/lib" ] && ENGINES+=("$e")
    done
fi

if [ "$(uname -s)" = Darwin ]; then
    export CC="${CC:-/usr/bin/clang}" CXX="${CXX:-/usr/bin/clang++}"
fi
GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)
# Framework deps (curl, catch2) from Conan, as scripts/install_local.sh fetches them.
if [ ! -d build/conan ]; then
    conan profile path revet >/dev/null 2>&1 || conan profile detect --name revet >/dev/null
    conan install . --output-folder=build/conan --build=missing -s build_type=Release -pr:h=revet -pr:b=revet \
        >/dev/null || exit 1
fi

TESTS=()
for src in tests/*sqlite*.cpp; do
    TESTS+=("$(basename "$src" .cpp)")
done

STATUS=0
SUMMARY=()
RESULTS=()
for engine in "${ENGINES[@]}"; do
    dir="build/ab-$engine"
    args=(-DCMAKE_BUILD_TYPE=Release -DBUILD_BENCHMARKS=ON "-DREVET_SQLITE_ENGINE=$engine")
    [ "$engine" != sqlite ] && args+=("-DREVET_SQLITE_ENGINE_DIR=$ENGINES_DIR/$engine")
    printf '\n\033[36m── %s ──\033[0m\n' "$engine"
    if ! cmake "${GEN[@]}" -S . -B "$dir" "${args[@]}" >"$dir.configure.log" 2>&1 ||
        ! cmake --build "$dir" -j "$JOBS" --target sqlite_torture "${TESTS[@]}" >"$dir.build.log" 2>&1; then
        echo "build failed: see $dir.configure.log and $dir.build.log"
        SUMMARY+=("$engine: build failed")
        STATUS=1
        continue
    fi

    passed=0
    failed=()
    for t in "${TESTS[@]}"; do
        if "$dir/$t" >"$dir/$t.log" 2>&1; then
            passed=$((passed + 1))
        else
            failed+=("$t")
        fi
    done
    echo "tests: $passed/${#TESTS[@]} passed${failed[*]:+ (failed: ${failed[*]}; logs in $dir/)}"
    [ ${#failed[@]} -ne 0 ] && STATUS=1

    # shellcheck disable=SC2086
    "$dir/sqlite_torture" ${TORTURE_ARGS:-} | tee "$dir/torture.log"
    torture=${PIPESTATUS[0]}
    [ "$torture" -ne 0 ] && STATUS=1
    RESULTS+=("$(grep '^RESULT ' "$dir/torture.log" || echo "RESULT engine=$engine torture_exit=$torture")")
    SUMMARY+=("$engine: tests $passed/${#TESTS[@]}, torture $([ "$torture" -eq 0 ] && echo ok || echo "FAILED ($torture)")")
done

printf '\n\033[36m── summary ──\033[0m\n'
printf '%s\n' "${SUMMARY[@]}"
printf '%s\n' "${RESULTS[@]}"
exit $STATUS
