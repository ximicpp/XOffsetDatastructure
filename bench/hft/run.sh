#!/bin/bash
# Builds the HFT demo (phase 1) and runs every case on one ITCH window.
#
#   bench/hft/run.sh --feed FILE [--out DIR] [--time] [--lat] [--ir] [--reps N]
#                    [--repeat N] [--max-updates N] [--jobs N] [--cpu N]
#                    [--replica] [--ckpt] [--ring] [--l6]
#
# FILE is a window cut by tools/itch_extract (.itch) or its cache (.feed,
# written next to the outputs on the first run). --time (default) runs the
# timed binary REPS times, one process per case, pinned to CPU (taskset, where
# there is one); a join process takes the snapshot and gets ready REPEAT times
# (default 21: the first into fresh memory, the others warm, see
# case_join.hpp). --lat times every update of the state case on its own, REPS
# processes per model (latency percentiles). --ir counts instructions with
# callgrind, JOBS processes at a time. The trading plan's cases are opt-in:
# --replica (V2: deltas to a replica against the event stream, 1 and 10 ms),
# --ckpt (V3: replay checkpoints), --ring (V5: per-packet latency through a
# shared-memory ring, REPS runs per format), --l6 (pre-touching the buffer
# before the open: the state case's slowest updates and page faults with and
# without, REPS runs, plus one traced run each; the takeover into a new
# buffer, a standby buffer and a pre-touched one, REPS runs; on Linux also
# a build that keeps retired blocks' pages, XBUFFER_RETIRE_DISCARD_BYTES=0;
# with --ir, the state's instructions with and without; --l6 with --ir and
# no other case counts only those). All write JSON lines to DIR;
# tools/summarize.py turns them into tables and checks that every model and
# format reaches the same digest. Record only; not a gate.
#
# The lists of models and formats, and some arguments, can be narrowed by
# environment variables (bench/hft/scorecard.sh, the trading scorecard, sets
# them): HFT_STATE, HFT_HOT, HFT_HOT_BATCHES (hot again with --batch N for
# each N), HFT_JOIN, HFT_JOIN_ARGS, HFT_REPLICA_FORMS, HFT_REPLICA_PERIODS,
# HFT_REPLICA_ARGS, HFT_REPLICA_TOUCHES (0: no run without a copy), HFT_REPLAY
# (1: also the replica of the default replication alone, --replay-only),
# HFT_CKPT_FORMS, HFT_CKPT_KINDS, HFT_CKPT_ARGS, HFT_RING_FORMATS. With --ir
# and --replica, the replica's four phases are counted for each form at its
# first period (without digests).
#
# Dependencies (paths by environment variable):
#   P2996_ROOT        P2996 Clang + libc++            (/opt/p2996-toolchain)
#   CISTA_INCLUDE     cista v0.16 include/            (/home/user/deps/cista/include)
#   ZPP_BITS_INCLUDE  dir with zpp_bits.h (v4.7.6)    (/home/user/deps/zpp_bits)
#   FLATBUFFERS_ROOT  flatbuffers v25.12.19 checkout, include/ and build/flatc
#                                                     (/home/user/deps/flatbuffers)
#   SBE_JAR           sbe-all 1.41.0 jar (needs java) (/home/user/deps/sbe-all-1.41.0.jar)
#   ZSTD_ROOT         zstd (include/, lib/) for the byte counts after zstd-3 of
#                     --replica and --ckpt; the system's when unset, none when
#                     neither links (those columns stay empty)
set -euo pipefail
cd "$(dirname "$0")/../.."
P2996_ROOT=${P2996_ROOT:-/opt/p2996-toolchain}
DEPS=${DEPS:-/home/user/deps}
CISTA_INCLUDE=${CISTA_INCLUDE:-$DEPS/cista/include}
ZPP_BITS_INCLUDE=${ZPP_BITS_INCLUDE:-$DEPS/zpp_bits}
FLATBUFFERS_ROOT=${FLATBUFFERS_ROOT:-$DEPS/flatbuffers}
FLATC=${FLATC:-$FLATBUFFERS_ROOT/build/flatc}
SBE_JAR=${SBE_JAR:-$DEPS/sbe-all-1.41.0.jar}
OUT=build/hft FEED="" TIME=0 LAT=0 IR=0 REPS=3 REPEAT=21 CUT="" JOBS=4 CPU=2 REPLICA=0 CKPT=0 RING=0 L6=0
while [ $# -gt 0 ]; do
  case "$1" in
    --feed) FEED=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    --time) TIME=1; shift ;;
    --lat) LAT=1; shift ;;
    --ir) IR=1; shift ;;
    --reps) REPS=$2; shift 2 ;;
    --repeat) REPEAT=$2; shift 2 ;;
    --max-updates) CUT="--max-updates $2"; shift 2 ;;
    --jobs) JOBS=$2; shift 2 ;;
    --cpu) CPU=$2; shift 2 ;;
    --replica) REPLICA=1; shift ;;
    --ckpt) CKPT=1; shift ;;
    --ring) RING=1; shift ;;
    --l6) L6=1; shift ;;
    *) sed -n '2,47p' "$0" >&2; exit 2 ;;
  esac
done
[ -n "$FEED" ] || { echo "--feed is required" >&2; exit 2; }
[ "$TIME$LAT$IR$REPLICA$CKPT$RING$L6" = 0000000 ] && TIME=1
# --l6 alone (with or without --ir) runs only pool forms: no codecs needed.
L6_ONLY=0
[ "$L6" = 1 ] && [ "$TIME$LAT$REPLICA$CKPT$RING" = 00000 ] && L6_ONLY=1
mkdir -p "$OUT/gen"

# Generated code (not committed): FlatBuffers and SBE codecs. Without flatc
# or the SBE jar (and java), the code already in DIR/gen is used (copied
# from a machine that has them).
if [ -x "$FLATC" ]; then "$FLATC" --cpp -o "$OUT/gen" bench/hft/schema/hft.fbs; fi
if [ -f "$SBE_JAR" ] && command -v java > /dev/null; then
  rm -rf "$OUT/gen/hft_sbe"
  java -Dsbe.output.dir="$OUT/gen" -Dsbe.target.language=Cpp -Dsbe.validation.stop.on.error=true \
    -jar "$SBE_JAR" bench/hft/schema/hft-sbe.xml 2>&1 | grep -v '^Picked up' || true
fi
if [ "$L6_ONLY" = 0 ]; then
  [ -f "$OUT/gen/hft_generated.h" ] || { echo "no FlatBuffers code in $OUT/gen (set FLATC)" >&2; exit 1; }
  [ -f "$OUT/gen/hft_sbe/Snapshot.h" ] || { echo "no SBE code in $OUT/gen (set SBE_JAR, needs java)" >&2; exit 1; }
fi

BOOST=$(grep -o 'external/boost/libs/[^|]*' cmake/XBufferDependencyLock.cmake | sort -u | sed 's/^/-isystem /')
SYSROOT=""
[ "$(uname)" = Darwin ] && SYSROOT="-isysroot $(xcrun --show-sdk-path)"
build() {  # build OUTPUT [flags...]
  local out=$1; shift
  "$P2996_ROOT/bin/clang++" -O2 -DNDEBUG -std=c++26 -freflection -fexpansion-statements -stdlib=libc++ $SYSROOT "$@" \
    -I. -Ibench/hft/include -I"$OUT/gen" -isystem "$CISTA_INCLUDE" -isystem "$ZPP_BITS_INCLUDE" \
    -isystem "$FLATBUFFERS_ROOT/include" $BOOST $ZSTD_CFLAGS bench/hft/hft_bench.cpp -o "$out" \
    -L"$P2996_ROOT/lib" -Wl,-rpath,"$P2996_ROOT/lib" $TRIPLE_RPATH $ZSTD_LIBS
}
# zstd, when it links (only for byte counts, never timed).
ZSTD_CFLAGS="-DHFT_NO_ZSTD" ZSTD_LIBS=""
ZI="" ZL=""
[ -n "${ZSTD_ROOT:-}" ] && ZI="-I$ZSTD_ROOT/include" && ZL="-L$ZSTD_ROOT/lib -Wl,-rpath,$ZSTD_ROOT/lib"
if printf '#include <zstd.h>\nint main(){return ZSTD_versionNumber()==0;}\n' |
   "$P2996_ROOT/bin/clang++" -x c++ - $SYSROOT $ZI $ZL -lzstd -o "$OUT/zstd_probe" 2> /dev/null; then
  ZSTD_CFLAGS="$ZI" ZSTD_LIBS="$ZL -lzstd"
fi
TRIPLE_RPATH=""
[ -d "$P2996_ROOT/lib/x86_64-unknown-linux-gnu" ] && TRIPLE_RPATH="-Wl,-rpath,$P2996_ROOT/lib/x86_64-unknown-linux-gnu"
[ -d "$P2996_ROOT/lib/aarch64-unknown-linux-gnu" ] && TRIPLE_RPATH="-Wl,-rpath,$P2996_ROOT/lib/aarch64-unknown-linux-gnu"
build "$OUT/hft_bench"
[ "$IR" = 1 ] && build "$OUT/hft_bench_ir" -DHFT_IR -g
# L6: retired blocks keep their pages (only Linux gives them back).
KEEP=""
if [ "$L6" = 1 ] && [ "$(uname)" = Linux ]; then
  build "$OUT/hft_bench_keep" -DXBUFFER_RETIRE_DISCARD_BYTES=0
  KEEP="$OUT/hft_bench_keep"
fi

# The normalized window, cached.
case "$FEED" in
  *.feed) ;;
  *) C="$OUT/$(basename "${FEED%.*}").feed"
     [ -f "$C" ] || "$OUT/hft_bench" --feed "$FEED" --case prepare --out "$C" > "$OUT/prepare.json"
     FEED=$C ;;
esac

XPOOL="xo_pool_kv20 xo_pool_kv19 xo_pool_s20 xo_pool_s19 xo_pool_x19 xo_pool_ext"
STATE=${HFT_STATE:-"pool std xo cista $XPOOL"}
HOT=${HFT_HOT:-"raw fixed sbe xo xo_view"}
HOT_BATCHES=${HFT_HOT_BATCHES:-}
JOIN=${HFT_JOIN:-"xo xo_compact xo_verified pool cista cista_checked zpp fb fb_verified sbe $XPOOL"}
JOIN_ARGS=${HFT_JOIN_ARGS:-}
REPLICA_FORMS=${HFT_REPLICA_FORMS:-"xo_pool_kv20 xo_pool_s19 xo_pool_ext"}
REPLICA_PERIODS=${HFT_REPLICA_PERIODS:-"1 10"}
REPLICA_ARGS=${HFT_REPLICA_ARGS:-}
REPLICA_TOUCHES=${HFT_REPLICA_TOUCHES:-1}
CKPT_FORMS=${HFT_CKPT_FORMS:-"xo xo_pool_s19 xo_pool_kv20"}
CKPT_KINDS=${HFT_CKPT_KINDS:-"compact image"}
CKPT_ARGS=${HFT_CKPT_ARGS:-}
RING_FORMATS=${HFT_RING_FORMATS:-"raw fixed sbe xo_view"}

"$OUT/hft_bench" --case handshake > "$OUT/handshake.json"

PIN=""
command -v taskset > /dev/null && PIN="taskset -c $CPU"
if [ "$TIME" = 1 ]; then
  : > "$OUT/time.jsonl"
  for r in $(seq "$REPS"); do
    for m in $STATE; do $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case state --model "$m" >> "$OUT/time.jsonl"; done
    for f in $HOT; do $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case hot --format "$f" >> "$OUT/time.jsonl"; done
    for b in $HOT_BATCHES; do
      for f in $HOT; do
        $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case hot --format "$f" --batch "$b" >> "$OUT/time.jsonl"
      done
    done
    for f in $JOIN; do
      $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case join --format "$f" --repeat "$REPEAT" $JOIN_ARGS >> "$OUT/time.jsonl"
    done
  done
fi

if [ "$LAT" = 1 ]; then
  : > "$OUT/lat.jsonl"
  for r in $(seq "$REPS"); do
    for m in $STATE; do $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case state --model "$m" --lat 1 >> "$OUT/lat.jsonl"; done
  done
fi

if [ "$REPLICA" = 1 ]; then
  : > "$OUT/replica.jsonl"
  for f in $REPLICA_FORMS; do
    for p in $REPLICA_PERIODS; do
      $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case replica --form "$f" --period-ms "$p" $REPLICA_ARGS >> "$OUT/replica.jsonl"
    done
  done
  # The replica of the default replication alone (the stream replayed, no
  # primary or delta beside it), REPS runs per form at the first period,
  # each followed by the hand-written pool applying the same updates (its
  # floor, timed in the same minute: times on a cloud VM drift between runs).
  if [ -n "${HFT_REPLAY:-}" ]; then
    for r in $(seq "$REPS"); do
      for f in $REPLICA_FORMS; do
        $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case replica --form "$f" --period-ms "${REPLICA_PERIODS%% *}" \
          --replay-only 1 --pretouch 1 >> "$OUT/replica.jsonl"
      done
      $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case state --model pool >> "$OUT/replica.jsonl"
    done
  fi
  # The baseline without a copy (XDeltaRecord::touches), on the smallest form.
  if [ "$REPLICA_TOUCHES" = 1 ]; then
    for p in $REPLICA_PERIODS; do
      $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case replica --form xo_pool_s19 --record touches --period-ms "$p" >> "$OUT/replica.jsonl"
    done
  fi
fi

if [ "$CKPT" = 1 ]; then
  : > "$OUT/ckpt.jsonl"
  mkdir -p "$OUT/ckpt_tmp"
  for f in $CKPT_FORMS; do
    for k in $CKPT_KINDS; do
      $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case ckpt --form "$f" --kind "$k" --dir "$OUT/ckpt_tmp" $CKPT_ARGS >> "$OUT/ckpt.jsonl"
    done
  done
fi

if [ "$RING" = 1 ]; then
  : > "$OUT/ring.jsonl"
  RCPU=1  # the publisher on CPU 1, the readers on 2 and 3
  command -v taskset > /dev/null || RCPU=-1
  for r in $(seq "$REPS"); do
    for f in $RING_FORMATS; do "$OUT/hft_bench" --feed "$FEED" $CUT --case ring --format "$f" --cpu "$RCPU" >> "$OUT/ring.jsonl"; done
  done
fi

if [ "$L6" = 1 ]; then
  : > "$OUT/l6.jsonl"
  L6_FORMS="xo_pool_s19 xo_pool_kv20"
  for r in $(seq "$REPS"); do
    for m in $L6_FORMS; do
      for p in 0 1; do
        $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case state --model "$m" --lat 1 --pretouch "$p" >> "$OUT/l6.jsonl"
      done
    done
  done
  # Traced: the fault count and the capacities around every update (slower).
  for b in "$OUT/hft_bench" $KEEP; do
    for m in $L6_FORMS; do
      for p in 0 1; do
        $PIN "$b" --feed "$FEED" $CUT --case state --model "$m" --faults 1 --pretouch "$p" >> "$OUT/l6.jsonl"
      done
    done
  done
  # The takeover: clone() into a new buffer; clone_into() a standby buffer
  # made at the open; the same with the primary and the standby pre-touched.
  for r in $(seq "$REPS"); do
    for sp in "0 0" "1 0" "1 1"; do
      set -- $sp
      $PIN "$OUT/hft_bench" --feed "$FEED" $CUT --case replica --form xo_pool_s19 --period-ms 1 \
        --standby "$1" --pretouch "$2" >> "$OUT/l6.jsonl"
    done
  done
fi

if [ "$IR" = 1 ]; then
  # One callgrind process per (case, name, phase); join counts its three
  # phases in one process (--ir all dumps each region on its own).
  mkdir -p "$OUT/cg"
  cg() {  # cg CASE NAME PHASE args...
    local c=$1 n=$2 ph=$3; shift 3
    local f="$OUT/cg/$c.$n.$ph"
    rm -f "$f" "$f".*
    # Same glibc setting as tools/perf_gate (rep movsb/stosb counted per byte otherwise).
    GLIBC_TUNABLES=glibc.cpu.x86_rep_movsb_threshold=0x7fffffffffffffff:glibc.cpu.x86_rep_stosb_threshold=0x7fffffffffffffff \
      valgrind --tool=callgrind --collect-atstart=no --callgrind-out-file="$f" \
      "$OUT/hft_bench_ir" --feed "$FEED" $CUT "$@" --ir "$ph" > "$f.json" 2> "$f.log"
    local ir
    for g in "$f" "$f".*; do
      [ -f "$g" ] || continue
      ir=$(awk '/^summary:/ {print $2}' "$g")
      local p=$ph
      [ "$ph" = all ] && p=$(awk -F': ' '/^desc: Trigger: Client Request:/ {print $4}' "$g")
      [ -n "$ir" ] && [ -n "$p" ] && printf '{"ir_case":"%s","name":"%s","phase":"%s","ir":%s,"run":%s}\n' \
        "$c" "$n" "$p" "$ir" "$(cat "$f.json")"
    done
    return 0
  }
  export -f cg
  export OUT FEED CUT
  {
    if [ "$L6_ONLY" = 0 ]; then
      for m in $STATE; do echo "state $m apply --case state --model $m"; done
      for f in $HOT; do echo "hot $f encode --case hot --format $f"; echo "hot $f read --case hot --format $f"; done
      for b in $HOT_BATCHES; do
        for f in $HOT; do
          for ph in encode read; do echo "hot_batch$b $f $ph --case hot --format $f --batch $b"; done
        done
      done
      for f in $JOIN; do echo "join $f all --case join --format $f --repeat 2 $JOIN_ARGS"; done
    fi
    if [ "$REPLICA" = 1 ]; then
      p1=${REPLICA_PERIODS%% *}
      for f in $REPLICA_FORMS; do
        for ph in primary encode apply event_apply; do
          echo "replica $f $ph --case replica --form $f --period-ms $p1 --digest-every 0"
        done
      done
    fi
    if [ "$L6" = 1 ]; then
      for p in 0 1; do echo "l6 xo_pool_s19.pretouch$p apply --case state --model xo_pool_s19 --pretouch $p"; done
    fi
  } | xargs -P "$JOBS" -L 1 bash -c 'cg "$@"' _ > "$OUT/ir.jsonl"
fi

python3 bench/hft/tools/summarize.py "$OUT"
