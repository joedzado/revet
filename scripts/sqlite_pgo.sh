#!/usr/bin/env bash
# Retrains vendor/sqlite/sqlite3.profdata, the profile cmake/sqlite_bundled.cmake optimizes the
# bundled SQLite with. Run it after changing the SQLite version, its options or its patch.
#
# It builds the bundled SQLite instrumented, runs Revet's SQLite test suites (the training
# workload: not the benchmarks, so revet_perf measures the profile rather than repeats it) and
# merges what they recorded. Needs clang and llvm-profdata (Xcode on macOS).
#
#   scripts/sqlite_pgo.sh [build-dir]
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build-sqlite-pgo}
profdata=$(command -v llvm-profdata || xcrun -f llvm-profdata)

cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_BENCHMARKS=OFF \
    -DREVET_SQLITE_ENGINE=sqlite -DREVET_SQLITE_SYSTEM=OFF -DREVET_SQLITE_PGO_GENERATE=ON >/dev/null
tests=()
for f in "$root"/tests/test_*sqlite*.cpp; do
    tests+=("$(basename "$f" .cpp)")
done
ninja -C "$build" "${tests[@]}"

rm -f "$build"/pgo-*.profraw
for t in "${tests[@]}"; do
    (cd "$build" && LLVM_PROFILE_FILE="$build/pgo-%p.profraw" "./$t" >/dev/null)
done
"$profdata" merge -o "$root/vendor/sqlite/sqlite3.profdata" "$build"/pgo-*.profraw
echo "wrote vendor/sqlite/sqlite3.profdata from: ${tests[*]}"
