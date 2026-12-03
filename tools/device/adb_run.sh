#!/bin/bash
# adb_run.sh PROGRAM ARGS...: CMAKE_CROSSCOMPILING_EMULATOR for an Android phone or emulator
# (tools/device/android_device.sh; ANDROID_SERIAL picks the device when several are attached).
# Pushes PROGRAM (once per content) to the device and runs it there with adb shell.
# An argument that is an absolute host path is mapped to $XO_DEV/fs<path>: an existing
# file or directory is pushed first; a path that does not exist yet is created on the
# device by the program and pulled back afterwards (e.g. --write DIR).
# Exit status = the program's exit status on the device, unchanged; 125 = the run could not be
# set up or its output could not be pulled back (an infrastructure failure, not a test result).
# ADB is the adb executable as one path (default: adb on PATH); it is not split into words, so
# pick the device with ANDROID_SERIAL (adb reads it), not with ADB="adb -s SERIAL".
# macOS bash 3.2 compatible.
set -u
ADB=${ADB:-adb}
DEV=${XO_DEV:-/data/local/tmp/xo}
STAMPS=${XO_ADB_STAMPS:-${TMPDIR:-/tmp}/xo-adb-stamps}
exe=$1; shift
q() { printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"; }
# CTest matches the combined stdout and stderr of the device program. ADB writes
# successful transfer summaries to either stream, depending on its version.
transfer() {
    local output
    output=$("$ADB" "$@" 2>&1) || { printf '%s\n' "$output" >&2; return 125; }
}
mkdir -p "$STAMPS" || exit 125
name=$(basename "$exe")
sum=$(shasum -a 256 "$exe" 2>/dev/null || sha256sum "$exe") || exit 125; sum=${sum%% *}
if [ "$(cat "$STAMPS/$name" 2>/dev/null)" != "$sum" ]; then
    "$ADB" shell "mkdir -p $(q "$DEV/bin")" >/dev/null || exit 125
    transfer push "$exe" "$DEV/bin/$name" || exit 125
    "$ADB" shell "chmod 755 $(q "$DEV/bin/$name")" >/dev/null || exit 125
    echo "$sum" > "$STAMPS/$name" || exit 125
fi
cmd="cd $(q "$DEV") && "
for v in $(env | sed -n 's/^\(XBUFFER_[A-Za-z0-9_]*\)=.*/\1/p; s/^\(MAPDEMO_[A-Za-z0-9_]*\)=.*/\1/p; s/^\(SLG_[A-Za-z0-9_]*\)=.*/\1/p'); do
    eval "val=\${$v}"; cmd="$cmd$v=$(q "$val") "
done
cmd="$cmd$(q "$DEV/bin/$name")"
pulls=""
for a in "$@"; do
    case "$a" in
        /*)
            r=$DEV/fs$a
            "$ADB" shell "rm -rf $(q "$r") && mkdir -p $(q "$(dirname "$r")")" >/dev/null || exit 125
            if [ -e "$a" ]; then
                transfer push "$a" "$(dirname "$r")/" || exit 125
            else
                pulls="$pulls$a
"
            fi
            cmd="$cmd $(q "$r")" ;;
        *) cmd="$cmd $(q "$a")" ;;
    esac
done
"$ADB" shell "$cmd"
rc=$?
printf '%s' "$pulls" | while IFS= read -r p; do
    [ -n "$p" ] || continue
    r=$DEV/fs$p
    if "$ADB" shell "test -e $(q "$r")" >/dev/null 2>&1; then
        mkdir -p "$(dirname "$p")" && transfer pull "$r" "$(dirname "$p")/" || exit 125
    fi
done
pull_rc=$?
[ "$rc" -eq 0 ] || exit "$rc"
exit "$pull_rc"
