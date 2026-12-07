#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mode=${1:-zero_alloc}
if [[ $# -gt 0 ]]; then shift; fi
case "$mode" in naive|zero_alloc|spsc) ;; *) echo "Invalid mode: $mode" >&2; exit 2;; esac
: "${FLAMEGRAPH_DIR:?Set FLAMEGRAPH_DIR to the Brendan Gregg FlameGraph checkout}"
bench=${BENCH_REPLAY:-./build_bench/cpp/benchmarks/bench_replay}
mkdir -p results
prefix="results/perf_$mode"
if [[ $# -eq 0 ]]; then
    [[ -s data/bench_1m.itch ]] || "$bench" --mode "$mode" >/dev/null
    set -- --feed data/bench_1m.itch
fi
perf stat -o "$prefix.stat" -e cycles,instructions,cache-references,cache-misses,L1-dcache-load-misses,LLC-load-misses,branch-misses \
    -- "$bench" --mode "$mode" --duration-sec 4 "$@"
perf record -F 997 -g -o "$prefix.data" -- "$bench" --mode "$mode" --duration-sec 4 "$@"
perf script -i "$prefix.data" | "$FLAMEGRAPH_DIR/stackcollapse-perf.pl" |
    "$FLAMEGRAPH_DIR/flamegraph.pl" > "$prefix.svg"
