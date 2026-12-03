#!/usr/bin/env bash
# Builds and checks one native client target (K8): full CTest plus the cross-compiler
# wire corpus against a reference written by the Linux x86-64 server build. Writes
# <build>/NATIVE_RESULT.md saying what actually ran.
#
#   tools/native_targets.sh TARGET [--std 20|23|26] [--build DIR] [--ref DIR] [-j N] [--] [cmake args]
#
# TARGET (toolchain files in cmake/toolchains/):
#   macos          host Apple clang, system libc++ (deployment target: the CMake default, 12.0 for C++20/23)
#   ios-sim        Xcode iOS simulator SDK; CTest through `xcrun simctl spawn`
#                  (boot a device first; -DXBUFFER_IOS_SIM_DEVICE=<udid> picks one)
#   android-arm64  NDK Clang + static libc++ ($ANDROID_NDK); CTest through qemu-aarch64
#                  by default; an ADB wrapper can run the programs on an emulator or device
#   mingw-x64      MinGW-w64 GCC on Linux; CTest through wine
#   msvc-x64       MSVC (cl, link) under wine, static CRT ($XBUFFER_MSVC_ROOT); CTest through wine
#   clang-cl-x64   clang-cl + lld-link with the MSVC STL and Windows SDK; CTest through wine
#   host           the host compiler, no toolchain file (e.g. writing the reference)
#
# --ref DIR: corpus from `test_cross_compiler_wire --write` on the reference build
# (Linux x86-64, GCC 16, C++26 reflection). This build must accept every reference wire
# (--read) and write the same bytes (diff -r). Without --ref only the corpus is written.
# Requires Bash, CMake/CTest 3.21+, Ninja, Python 3.10+ and the target toolchain and runner.
# Parallelism: the build uses -j N (default: every online processor). CTest uses -j N when it
# is given; otherwise CTEST_PARALLEL_LEVEL when the environment sets it; otherwise the default.
# Exit status: 0 when every step that ran passed.
set -uo pipefail
# Runs under macOS bash 3.2 too: no empty-array expansions under set -u.

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
TARGET=${1:-}
if [[ "$TARGET" == "--help" || "$TARGET" == "-h" ]]; then
    sed -n '2,/^set -/p' "$0" | sed '$d'
    exit 0
fi
[[ -n "$TARGET" ]] || { echo "usage: $0 TARGET [options] (see --help)" >&2; exit 2; }
shift
STD=20
BUILD=""
REF=""
JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
JOBS_GIVEN=0
EXTRA=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        --std|--build|--ref|-j)
            [[ -n "${2:-}" ]] || { echo "$1 requires an argument" >&2; exit 2; } ;;
    esac
    case "$1" in
        --std) STD=$2; shift 2 ;;
        --build) BUILD=$2; shift 2 ;;
        --ref) REF=$(cd "$2" && pwd -P) || exit 2; shift 2 ;;
        -j) JOBS=$2; JOBS_GIVEN=1; shift 2 ;;
        --) shift; EXTRA+=("$@"); break ;;
        *) EXTRA+=("$1"); shift ;;
    esac
done
BUILD=${BUILD:-$REPO/build/native-$TARGET-c++$STD}
TC=$REPO/cmake/toolchains
ARGS=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DXBUFFER_CXX_STANDARD="$STD")
case "$TARGET" in
    macos) ;;
    ios-sim) ARGS+=(-DCMAKE_TOOLCHAIN_FILE="$TC/ios-simulator.cmake") ;;
    android-arm64) ARGS+=(-DCMAKE_TOOLCHAIN_FILE="$TC/android-arm64.cmake" -DXBUFFER_ANDROID_QEMU=ON) ;;
    mingw-x64) ARGS+=(-DCMAKE_TOOLCHAIN_FILE="$TC/mingw-w64-x86_64.cmake") ;;
    msvc-x64) ARGS+=(-DCMAKE_TOOLCHAIN_FILE="$TC/msvc-wine-x86_64.cmake") ;;
    clang-cl-x64) ARGS+=(-DCMAKE_TOOLCHAIN_FILE="$TC/clang-cl-x86_64.cmake") ;;
    host) ;;
    *) echo "unknown target: $TARGET" >&2; exit 2 ;;
esac
# Ubuntu 24.04's wine 9.0 aborts at startup ("free(): invalid pointer") whenever TMPDIR
# is set, even to /tmp (cloud containers set TMPDIR=/tmp; first seen 2026-11-18). Every wine
# run below (the MSVC tools, CTest's emulator) inherits this shell's environment.
case "$TARGET" in mingw-x64|msvc-x64|clang-cl-x64) unset TMPDIR ;; esac
mkdir -p "$BUILD" || exit 2
BUILD=$(cd "$BUILD" && pwd -P) || exit 2
CORPUS=$BUILD/corpus
if [[ -n "$REF" && ( "$REF" == "$CORPUS" || "$REF" == "$CORPUS/"* || "$CORPUS" == "$REF/"* ) ]]; then
    echo "reference corpus and output corpus must be separate directories" >&2
    exit 2
fi
LOG=$BUILD/native-logs
mkdir -p "$LOG" || exit 2
R=$BUILD/NATIVE_RESULT.md
STATUS=0
rows=()
step() {  # step NAME LOGFILE CMD...: run, record one result row
    local name=$1 log=$2; shift 2
    if "$@" > "$log" 2>&1; then
        rows+=("| $name | passed | \`${log#$BUILD/}\` |")
    else
        rows+=("| $name | **failed** (rc $?) | \`${log#$BUILD/}\` |")
        STATUS=1
    fi
}

step configure "$LOG/configure.log" cmake -S "$REPO" -B "$BUILD" "${ARGS[@]}" ${EXTRA[@]+"${EXTRA[@]}"}
if [[ $STATUS -eq 0 ]]; then
    step build "$LOG/build.log" cmake --build "$BUILD" --parallel "$JOBS"
fi
BUILT=$STATUS
if [[ $STATUS -eq 0 ]]; then
    step "CTest inventory" "$LOG/ctest-registered.json" ctest --test-dir "$BUILD" --show-only=json-v1
    CTEST_JOBS=$JOBS
    [[ $JOBS_GIVEN -eq 0 && -n "${CTEST_PARALLEL_LEVEL:-}" ]] && CTEST_JOBS=$CTEST_PARALLEL_LEVEL
    step ctest "$LOG/ctest.log" env "CTEST_PARALLEL_LEVEL=$CTEST_JOBS" \
        ctest --test-dir "$BUILD" --no-tests=error --output-on-failure --timeout 1800 --output-junit "$LOG/ctest.xml"
    summary=$(grep -E 'tests passed|tests failed' "$LOG/ctest.log" | tail -1)
    [[ -n "$summary" ]] && rows+=("| ctest summary | $summary | |")
fi

# Use CTest's argv and working directory, including any emulator arguments.
# Its human-readable -N -V output is not shell input.
wire() {
    python3 - "$LOG/ctest-registered.json" "$@" <<'PY'
import json
from pathlib import Path
from shlex import join
import subprocess
import sys

with open(sys.argv[1], encoding="utf-8") as stream:
    tests = json.load(stream)["tests"]
matches = [test for test in tests if test["name"] == "test_cross_compiler_wire"]
if len(matches) != 1 or not matches[0].get("command"):
    sys.exit("CTest did not register a command for test_cross_compiler_wire")

test = matches[0]
command = test["command"]
args = sys.argv[2:]
if not args:
    for index, argument in enumerate(command):
        if Path(argument).name in ("test_cross_compiler_wire", "test_cross_compiler_wire.exe"):
            print(join(command[:index]) or "native")
            break
    else:
        sys.exit("CTest's wire command does not contain the wire executable")
else:
    workdir = next((p["value"] for p in test["properties"] if p["name"] == "WORKING_DIRECTORY"), None)
    result = subprocess.run(command + args, cwd=workdir)
    sys.exit(result.returncode if result.returncode >= 0 else 128 - result.returncode)
PY
}
write_wire() {
    rm -rf "$CORPUS" && wire --write "$CORPUS"
}
# The corpus is checked whenever the build passed, also after a failed CTest.
EMU=""
if [[ $BUILT -eq 0 ]]; then
    if EMU=$(wire 2>"$LOG/corpus-command.log"); then
        step "corpus write" "$LOG/corpus-write.log" write_wire
        if [[ -n "$REF" ]]; then
            step "corpus read (reference wires accepted, same bytes)" "$LOG/corpus-read.log" wire --read "$REF"
            step "corpus diff -r against reference" "$LOG/corpus-diff.log" diff -r "$REF" "$CORPUS"
        else
            rows+=("| corpus read / diff | not run: no --ref | |")
        fi
    else
        rows+=("| corpus | **failed**: CTest wire command unavailable | \`native-logs/corpus-command.log\` |")
        STATUS=1
    fi
fi

CXX=$(sed -n 's/^set(CMAKE_CXX_COMPILER "\(.*\)")$/\1/p' "$BUILD"/CMakeFiles/*/CMakeCXXCompiler.cmake 2>/dev/null | head -1)
{
    echo "# Native target $TARGET, C++$STD"
    echo
    if [[ -e "$REPO/.git" ]] && REV=$(git -C "$REPO" rev-parse HEAD 2>/dev/null); then
        git -C "$REPO" diff --quiet || REV="$REV (dirty)"
    elif [[ -s "$REPO/.xo-commit" ]]; then
        REV="$(tr -d ' \r\n' < "$REPO/.xo-commit") (exported source tree, from .xo-commit)"
    elif [[ -f "$REPO/SOURCE_MANIFEST.json" && -f "$REPO/XBUFFER_VERSION" ]]; then
        REV="source archive $(cat "$REPO/XBUFFER_VERSION")"
    else
        REV="source tree without .git (exported)"
    fi
    echo "- $(date -u +%Y-%m-%dT%H:%M:%SZ), $REV"
    echo "- compiler: \`$CXX\` — $("${CXX:-false}" --version 2>/dev/null | head -1)"
    echo "- machine: $(uname -srm)"
    echo "- CTest wire runner: ${EMU:-unavailable}"
    echo "- extra CMake arguments: ${EXTRA[*]+${EXTRA[*]}}"
    [[ -n "$REF" ]] && echo "- reference corpus: \`$REF\` ($(ls "$REF" | wc -l) files)"
    echo
    echo "| step | result | log |"
    echo "| --- | --- | --- |"
    printf '%s\n' "${rows[@]}"
} > "$R"
cat "$R"
exit $STATUS
