#!/bin/bash
# The trading scorecard (docs/PERFORMANCE.md, "Trading scorecard"): the cases
# of bench/hft and bench/shm that its cells read, on the recommended layout
# (one XBuffer per shard, the pool with the library's XIdIndex reserved before
# the open: xo_pool_x19), then tools/scorecard.py writes DIR/scorecard.md.
#
#   bench/hft/scorecard.sh --feed FILE [--out DIR] [--ir] [--reps N]
#                          [--repeat N] [--shm-seconds S] [--max-updates N]
#
# FILE is the ITCH window of bench/hft/README.md (or its .feed cache). --ir
# counts the instructions the cells are judged on (callgrind; cloud x86_64);
# without it only times are taken (the Apple M4 run, report only). The cases:
#
#   state     pool and xo_pool_x19: every update of the window (--time, --lat)
#   join      xo_pool_x19 (admit) and xo_pool_x19_verified (full check)
#             against pool, zpp, fb, fb_verified, sbe, cista, cista_checked,
#             with xo_compact and xo_verified (nested) for reference;
#             --order-index 1: a nested client builds its order index to be
#             ready
#   hot       raw (type tag and length checked), fixed, sbe: the feed's
#             packets, and packets of exactly 1 and 48 updates
#   replica   xo_pool_x19, 1 ms periods, a prefaulted standby for the takeover;
#             and the replaying replica alone (--replay-only, REPS runs)
#   ckpt      xo_pool_x19, compact checkpoints, N = 10 s
#   ring      raw, fixed, sbe through a shared-memory ring (REPS runs)
#   shm       bench/shm: the writer alone, four lease readers, and two lease
#             plus two copy readers (S seconds each, default 60)
#
# Dependencies and environment variables: those of run.sh and bench/shm/run.sh.
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=build/hft-scorecard FEED="" IR="" REPS=3 REPEAT=21 SHM_SECONDS=60 CUT=""
while [ $# -gt 0 ]; do
  case "$1" in
    --feed) FEED=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    --ir) IR=--ir; shift ;;
    --reps) REPS=$2; shift 2 ;;
    --repeat) REPEAT=$2; shift 2 ;;
    --shm-seconds) SHM_SECONDS=$2; shift 2 ;;
    --max-updates) CUT="--max-updates $2"; shift 2 ;;
    *) sed -n '2,29p' "$0" >&2; exit 2 ;;
  esac
done
[ -n "$FEED" ] || { echo "--feed is required" >&2; exit 2; }
mkdir -p "$OUT"

export HFT_STATE="pool xo_pool_x19"
export HFT_HOT="raw fixed sbe"
export HFT_HOT_BATCHES="1 48"
export HFT_JOIN="xo_pool_x19 xo_pool_x19_verified pool zpp fb fb_verified sbe cista cista_checked xo_compact xo_verified"
export HFT_JOIN_ARGS="--order-index 1"
export HFT_REPLICA_FORMS="xo_pool_x19"
export HFT_REPLICA_PERIODS="1"
export HFT_REPLICA_ARGS="--standby 1 --pretouch 1"
export HFT_REPLICA_TOUCHES=0
export HFT_REPLAY=1
export HFT_CKPT_FORMS="xo_pool_x19"
export HFT_CKPT_KINDS="compact"
export HFT_CKPT_ARGS="--every 10"
export HFT_RING_FORMATS="raw fixed sbe"
bench/hft/run.sh --feed "$FEED" --out "$OUT" --time --lat --replica --ckpt --ring $IR --reps "$REPS" \
  --repeat "$REPEAT" $CUT

bench/shm/run.sh --out "$OUT/shm" --short "$SHM_SECONDS" --seconds "$SHM_SECONDS" --runs alone,lease4,stress \
  > "$OUT/shm.jsonl" || echo "bench/shm reported a failure (see $OUT/shm.jsonl)" >&2

{
  uname -a
  if command -v lscpu > /dev/null; then lscpu | grep -E '^(Model name|CPU\(s\)|L1d|L2)'; else sysctl -n machdep.cpu.brand_string 2> /dev/null || true; fi
  "${P2996_ROOT:-/opt/p2996-toolchain}/bin/clang++" --version | head -1
  command -v valgrind > /dev/null && valgrind --version
  git rev-parse HEAD
  git status --porcelain | head -20
} > "$OUT/env.txt" 2>&1 || true
python3 bench/hft/tools/scorecard.py "$OUT"
