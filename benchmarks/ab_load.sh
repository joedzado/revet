#!/usr/bin/env bash
# Interleaved A/B of `revet_perf load` between two binaries (e.g. main vs. a branch).
# Runs alternate base/cand so machine noise hits both; reports the median of each.
#
#   benchmarks/ab_load.sh <base/revet_perf> <cand/revet_perf> [rounds] -- [load args...]
#   benchmarks/ab_load.sh old/revet_perf build/revet_perf 5 -- --path /app/page --conns 8 --seconds 3
set -euo pipefail
base=$1 cand=$2 rounds=${3:-5}
shift 3 || true
[[ ${1:-} == -- ]] && shift
args=("$@")

run() { "$1" load "${args[@]}" 2>/dev/null | awk '/req\/s/{r=$1} /latency/{p50=$6; p99=$10} END{print r, p50, p99}'; }

declare -a br bp bq cr cp cq
for ((i = 0; i < rounds; i++)); do
    read -r r p q < <(run "$base"); br+=("$r"); bp+=("$p"); bq+=("$q")
    read -r r p q < <(run "$cand"); cr+=("$r"); cp+=("$p"); cq+=("$q")
done
med() { printf '%s\n' "$@" | sort -g | awk '{a[NR]=$1} END{print (NR%2)?a[(NR+1)/2]:(a[NR/2]+a[NR/2+1])/2}'; }
mbr=$(med "${br[@]}") mcr=$(med "${cr[@]}") mbp=$(med "${bp[@]}") mcp=$(med "${cp[@]}") mbq=$(med "${bq[@]}") mcq=$(med "${cq[@]}")
printf 'load %s  (median of %d)\n' "${args[*]}" "$rounds"
printf '  req/s   base %9.0f  cand %9.0f  %+6.1f%%\n' "$mbr" "$mcr" "$(echo "($mcr-$mbr)/$mbr*100" | bc -l)"
printf '  p50 us  base %9.1f  cand %9.1f  %+6.1f%%\n' "$mbp" "$mcp" "$(echo "($mcp-$mbp)/$mbp*100" | bc -l)"
printf '  p99 us  base %9.1f  cand %9.1f  %+6.1f%%\n' "$mbq" "$mcq" "$(echo "($mcq-$mbq)/$mbq*100" | bc -l)"
