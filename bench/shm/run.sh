#!/bin/bash
# Trading plan V4: shared memory publication (xbuffer_shm_publish.hpp).
# Builds bench/shm/shm_stress.cpp and tests/test_shm_publish.cpp with the
# P2996 toolchain (-O2, libc++), runs the test (and, where the host compiler
# has ThreadSanitizer, its thread case under it), then the stress runs, one
# JSON line each (record only; exit 1 on a torn or older read, a failed
# crash check, or a test failure):
#
#   alone    the writer with no reader                    (--short seconds)
#   lease4   four lease readers                           (--short seconds)
#   paced    two lease and two copy readers, 1 ms between reads (--short)
#   stress   two lease and two copy readers               (--seconds, 600)
#   writer   the same, the writer killed again and again  (--short seconds)
#   reader   the same, lease holders killed               (--short seconds)
#   churn    the same, plus short-lived lease readers opened, closed and
#            killed all the time, the writer reaping at every publication
#                                                         (--short seconds)
#
#   bench/shm/run.sh [--out DIR] [--seconds S] [--short S] [--runs LIST]
#
# --runs (comma separated names from the list above; the trading scorecard
# passes alone,lease4,stress) runs only those, without the test and its
# ThreadSanitizer case. The writer's publish time alone and with readers is
# its impact on the writer; bench/shm/README.md has the fields.
set -euo pipefail
cd "$(dirname "$0")/../.."
P2996_ROOT=${P2996_ROOT:-/opt/p2996-toolchain}
OUT=build/shm SECONDS_MAIN=600 SHORT=60 RUNS=""
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT=$2; shift 2 ;;
    --seconds) SECONDS_MAIN=$2; shift 2 ;;
    --short) SHORT=$2; shift 2 ;;
    --runs) RUNS=",$2,"; shift 2 ;;
    *) echo "usage: $0 [--out DIR] [--seconds S] [--short S] [--runs LIST]" >&2; exit 2 ;;
  esac
done
mkdir -p "$OUT"
BOOST=$(grep -o 'external/boost/libs/[^|]*' cmake/XBufferDependencyLock.cmake | sort -u | sed 's/^/-isystem /')
SYSROOT="" RT="-lrt -lpthread"
if [ "$(uname)" = Darwin ]; then SYSROOT="-isysroot $(xcrun --show-sdk-path)"; RT=""; fi
TRIPLE_RPATH=""
for T in x86_64-unknown-linux-gnu aarch64-unknown-linux-gnu; do
  [ -d "$P2996_ROOT/lib/$T" ] && TRIPLE_RPATH="-Wl,-rpath,$P2996_ROOT/lib/$T"
done
build() {
  local src=$1; shift
  "$P2996_ROOT/bin/clang++" -O2 -DNDEBUG "$@" -std=c++26 -freflection -fexpansion-statements -stdlib=libc++ $SYSROOT \
    -I. -Itests/support $BOOST "$src" -L"$P2996_ROOT/lib" -Wl,-rpath,"$P2996_ROOT/lib" $TRIPLE_RPATH $RT
}
build bench/shm/shm_stress.cpp -o "$OUT/shm_stress"

FAIL=0
if [ -z "$RUNS" ]; then
  build tests/test_shm_publish.cpp -UNDEBUG -o "$OUT/test_shm_publish"
  "$OUT/test_shm_publish" > "$OUT/test.log" 2>&1 || FAIL=1
  echo "{\"run\":\"test\",\"ok\":$([ $FAIL = 0 ] && echo true || echo false)}"
  # The thread case under ThreadSanitizer, with the host's compiler.
  for CXX in g++ clang++; do
    command -v $CXX > /dev/null || continue
    if $CXX -std=c++20 -O1 -g -fsanitize=thread -I. -Itests/support $SYSROOT tests/test_shm_publish.cpp \
         -o "$OUT/test_shm_publish_tsan" $RT 2> "$OUT/tsan_build.log"; then
      TSAN_OK=true
      TSAN_OPTIONS="halt_on_error=1" "$OUT/test_shm_publish_tsan" > "$OUT/tsan.log" 2>&1 || { TSAN_OK=false; FAIL=1; }
      echo "{\"run\":\"tsan\",\"compiler\":\"$CXX\",\"warnings\":$(grep -c 'WARNING: ThreadSanitizer' "$OUT/tsan.log" || true),\"ok\":$TSAN_OK}"
    else
      echo "{\"run\":\"tsan\",\"compiler\":\"$CXX\",\"skipped\":\"no ThreadSanitizer build ($OUT/tsan_build.log)\"}"
    fi
    break
  done
fi

run() {
  local name=$1; shift
  [ -z "$RUNS" ] || [[ "$RUNS" == *",$name,"* ]] || return 0
  if "$OUT/shm_stress" "$@" > "$OUT/$name.json"; then :; else FAIL=1; fi
  echo "{\"run\":\"$name\",\"result\":$(cat "$OUT/$name.json")}"
}
run alone --seconds "$SHORT" --readers 0
run lease4 --seconds "$SHORT" --readers 4 --lease 4
run paced --seconds "$SHORT" --readers 4 --lease 2 --reader-pause-us 1000
run stress --seconds "$SECONDS_MAIN" --readers 4 --lease 2
run writer --seconds "$SHORT" --readers 4 --lease 2 --crash writer
run reader --seconds "$SHORT" --readers 4 --lease 2 --crash reader
run churn --seconds "$SHORT" --readers 4 --lease 2 --crash churn
exit $FAIL
