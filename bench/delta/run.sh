#!/bin/bash
# Builds bench/delta/touch_scan_bench.cpp with the P2996 toolchain (-O2,
# libc++) and runs it over payload sizes 16 / 18 / 30 MiB and 7 / 48 / 480
# touches per period, for a copy and a touches baseline, alone and with a
# second baseline (--second 3). Prints one JSON line per run (wall clock),
# and with --ir also the instructions per delta and per period's edit
# (callgrind, the glibc setting of tools/perf_gate). Record only; not a gate.
#
#   bench/delta/run.sh [--out DIR] [--periods N] [--ir]
#
# To compare two library versions, run it in a checkout of each: the "hash"
# of a run (every delta's bytes) must not change unless the frame did.
set -euo pipefail
cd "$(dirname "$0")/../.."
P2996_ROOT=${P2996_ROOT:-/opt/p2996-toolchain}
OUT=build/touch-scan PERIODS=5000 IR=0
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    --periods) PERIODS=$2; shift 2 ;;
    --ir) IR=1; shift ;;
    *) echo "usage: $0 [--out DIR] [--periods N] [--ir]" >&2; exit 2 ;;
  esac
done
mkdir -p "$OUT"
BOOST=$(grep -o 'external/boost/libs/[^|]*' cmake/XBufferDependencyLock.cmake | sort -u | sed 's/^/-isystem /')
SYSROOT=""
[ "$(uname)" = Darwin ] && SYSROOT="-isysroot $(xcrun --show-sdk-path)"
TRIPLE_RPATH=""
for T in x86_64-unknown-linux-gnu aarch64-unknown-linux-gnu; do
  [ -d "$P2996_ROOT/lib/$T" ] && TRIPLE_RPATH="-Wl,-rpath,$P2996_ROOT/lib/$T"
done
build() {
  "$P2996_ROOT/bin/clang++" -O2 -DNDEBUG "$@" -std=c++26 -freflection -fexpansion-statements -stdlib=libc++ $SYSROOT \
    -I. $BOOST bench/delta/touch_scan_bench.cpp -L"$P2996_ROOT/lib" -Wl,-rpath,"$P2996_ROOT/lib" $TRIPLE_RPATH
}
build -o "$OUT/touch_scan"
[ "$IR" = 1 ] && build -DTOUCH_SCAN_IR -o "$OUT/touch_scan_ir"

for REC in copy touches; do
  for SECOND in 0 3; do
    for MB in 16 18 30; do
      for T in 7 48 480; do
        "$OUT/touch_scan" --mb "$MB" --touches "$T" --record "$REC" --second "$SECOND" --periods "$PERIODS" --verify
        [ "$IR" = 1 ] || continue
        for W in encode edit; do
          F="$OUT/callgrind.$REC.$SECOND.$MB.$T.$W"
          GLIBC_TUNABLES=glibc.cpu.x86_rep_movsb_threshold=0x7fffffffffffffff:glibc.cpu.x86_rep_stosb_threshold=0x7fffffffffffffff \
            valgrind --tool=callgrind --collect-atstart=no --callgrind-out-file="$F" \
            "$OUT/touch_scan_ir" --mb "$MB" --touches "$T" --record "$REC" --second "$SECOND" --periods 500 --ir "$W" \
            > /dev/null 2> "$F.log"
          echo "{\"record\":\"$REC\",\"second\":$SECOND,\"mb\":$MB,\"touches\":$T,\"ir\":\"$W\",\"per_period\":$(awk '/^summary:/ {printf "%.0f", $2 / 500}' "$F")}"
        done
      done
    done
  done
done
