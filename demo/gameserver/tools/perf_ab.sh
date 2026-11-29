#!/usr/bin/env bash
# Same-machine A/B of the game server demo (demo/gameserver/README.md): the
# `perf` scenario of run_faults.sh (a fixed 20,000 commands a second) with two
# sets of binaries in turns, A B A B A B, and the median of each set.
#
#   demo/gameserver/tools/perf_ab.sh A_BIN_DIR B_BIN_DIR [RUNS]
#
# Both sets play against the bots of B_BIN_DIR, so only the servers differ.
# Prints, per set, the median of the logic nodes' and the gateway's CPU per
# command, p50, p99, throughput and the nodes' RSS, and B / A. On a shared machine compare only the ratios.
# Env: OUT_DIR (default a new temporary directory), and run_faults.sh's.
set -uo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
A=$(cd "${1:?usage: perf_ab.sh A_BIN_DIR B_BIN_DIR [RUNS]}" && pwd)
B=$(cd "${2:?usage: perf_ab.sh A_BIN_DIR B_BIN_DIR [RUNS]}" && pwd)
RUNS=${3:-3}
OUT=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/gsperf.XXXXXX")}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

# Each set's servers with B's bots.
for side in A B; do
    src=$A
    [[ $side == B ]] && src=$B
    mkdir -p "$OUT/bin$side"
    for f in gs_logic gs_logic_v1 gs_gateway; do ln -sf "$src/$f" "$OUT/bin$side/$f"; done
    ln -sf "$B/gs_bot" "$OUT/bin$side/gs_bot"
done

for ((r = 1; r <= RUNS; r++)); do
    for side in A B; do
        echo "[perf_ab] run $r: $side" >&2
        OUT_DIR="$OUT/$side$r" "$HERE/run_faults.sh" "$OUT/bin$side" perf >"$OUT/$side$r.log" 2>&1
        grep -m1 '^perf ' "$OUT/$side$r.log" >&2
    done
done

python3 - "$OUT" "$RUNS" <<'PY'
import statistics, sys
out, runs = sys.argv[1], int(sys.argv[2])
cols = ["cpu_us_per_command", "gateway_cpu_us_per_command", "p50_us", "p99_us", "cmd_per_s", "node_rss_mib"]
med = {}
for side in "AB":
    rows = []
    for r in range(1, runs + 1):
        try:
            lines = open(f"{out}/{side}{r}/perf/perf.tsv").read().split("\n")
            rows.append(dict(zip(lines[0].split("\t"), lines[1].split("\t"))))
        except OSError:
            pass
    med[side] = {}
    for c in cols:
        v = [float(x[c]) for x in rows if x.get(c, "NA") != "NA"]
        med[side][c] = statistics.median(v) if v else None
        print(f"{side} {c}: runs {' '.join(x.get(c, 'NA') for x in rows)}  median {med[side][c]}")
print()
for c in cols:
    a, b = med["A"][c], med["B"][c]
    print(f"B/A {c}: {b / a:.3f}" if a and b else f"B/A {c}: NA")
PY
echo "logs: $OUT"
