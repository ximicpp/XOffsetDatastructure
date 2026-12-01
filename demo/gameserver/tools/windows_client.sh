#!/usr/bin/env bash
# The Windows client of the game server demo, built and run on Linux:
# gs_client_noexc and the client core's unit tests compiled by the real MSVC
# (cl.exe under wine, cmake/toolchains/msvc-wine-x86_64.cmake) for C++20 with
# no exceptions (/EHs-c-, _HAS_EXCEPTIONS=0: the way game engines build),
# the unit tests run under wine, then the windows-client fault scenario
# (run_faults.sh) with that gs_client.exe against the Linux servers.
#
#   demo/gameserver/tools/windows_client.sh BIN_DIR [BUILD_DIR]
#
# BIN_DIR holds the Linux gs_logic, gs_gateway and gs_bot (the gateway, the
# nodes and the save check). BUILD_DIR is the MSVC build tree (default
# build/gameserver-msvc in the repository). Env: XBUFFER_MSVC_ROOT (default
# /opt/msvc), WINE (default wine), and run_faults.sh's (REDIS_SERVER,
# REDIS_CLI, GS_FAULTS_PORT, OUT_DIR). Exit status 0 when the build, the unit
# tests and the scenario pass.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
BIN=${1:?usage: windows_client.sh BIN_DIR [BUILD_DIR]}
BUILD=${2:-$REPO/build/gameserver-msvc}
WINE=${WINE:-wine}
# wine and the MSVC tools fail with some sandboxes' TMPDIR; they use their own.
unset TMPDIR
export WINEDEBUG=${WINEDEBUG:--all}

log() { printf '[windows-client %s] %s\n' "$(date -u +%H:%M:%S)" "$*" >&2; }

log "configure: MSVC C++20 under wine ($BUILD)"
cmake -S "$REPO" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DXBUFFER_CXX_STANDARD=20 \
    -DCMAKE_TOOLCHAIN_FILE="$REPO/cmake/toolchains/msvc-wine-x86_64.cmake" \
    -DXBUFFER_BUILD_GAMESERVER_DEMO=ON >"$BUILD.configure.log" 2>&1 ||
    { tail -n 30 "$BUILD.configure.log" >&2; exit 1; }
log "build: gs_client_noexc, gs_client_tests_noexc"
cmake --build "$BUILD" --target gs_client_noexc gs_client_tests_noexc >"$BUILD.build.log" 2>&1 ||
    { grep -E 'error|FAILED' "$BUILD.build.log" | head -n 40 >&2; exit 1; }

# Both programs were compiled without exceptions, and nothing turned them on.
cmds=$(ninja -C "$BUILD" -t commands gs_client_noexc gs_client_tests_noexc 2>/dev/null | grep -E '/msvc-wine/cl ' || true)
if [[ -z $cmds ]] || grep -v -- '/EHs-c-' <<< "$cmds" | grep -q . || grep -q -- '/EHsc' <<< "$cmds"; then
    log "FAILED: a compile command of the client lacks /EHs-c- or has /EHsc"
    exit 1
fi
log "every compile command of the client has /EHs-c- and no /EHsc ($(wc -l <<< "$cmds") commands)"

EXE_DIR=$BUILD/bin/Release
log "unit tests under wine"
"$WINE" "$EXE_DIR/gs_client_tests_noexc.exe"

log "windows-client scenario with gs_client_noexc.exe"
GS_CLIENT_EXE=$EXE_DIR/gs_client_noexc.exe WINE=$WINE bash "$HERE/run_faults.sh" "$BIN" windows-client
