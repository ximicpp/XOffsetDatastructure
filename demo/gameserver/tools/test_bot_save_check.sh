#!/usr/bin/env bash
# The bot's save check (CTest gameserver_bot_save_check):
#
#   test_bot_save_check.sh BIN_DIR
#
# run_demo.sh runs a small cluster with a stand-in gs_bot that runs the real
# one twice against it, with the check pointed at a port where nothing
# listens:
# 1. --verify 2: the run fails, the report counts 2 saves checked and 0
#    matched, and the game traffic itself completed (an unreachable Redis is
#    a failed check, never a skipped one).
# 2. --verify 0 (other players): the run passes and the bot never tries to
#    reach Redis.
# Needs redis-server and redis-cli (run_demo.sh starts its own Redis).
set -euo pipefail

export GS_REAL_BIN=${1:?usage: test_bot_save_check.sh BIN_DIR}
tool_dir=$(cd "$(dirname "$0")" && pwd)
fixture=$(mktemp -d "${TMPDIR:-/tmp}/xbuffer-save-check.XXXXXX")
trap 'rm -rf "$fixture"' EXIT
mkdir "$fixture/bin"
ln -s "$GS_REAL_BIN/gs_logic" "$fixture/bin/gs_logic"
ln -s "$GS_REAL_BIN/gs_gateway" "$fixture/bin/gs_gateway"
export OUT_DIR=$fixture/out
# A port with no listener: bound and closed again by the shell.
export GS_CHECK_REDIS=127.0.0.1:$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
cat >"$fixture/bin/gs_bot" <<'BOT'
#!/usr/bin/env bash
# Later options win: the check's Redis, the sample size and the report.
set -euo pipefail
fail() { echo "test_bot_save_check: $*" >&2; exit 1; }
field() { python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$1" "$2"; }
status=0
"$GS_REAL_BIN/gs_bot" "$@" --hostile 0 --redis "$GS_CHECK_REDIS" --verify 2 \
    --report "$OUT_DIR/required.json" >"$OUT_DIR/required.out" 2>"$OUT_DIR/required.log" || status=$?
tail -n 3 "$OUT_DIR/required.out"
[[ $status == 1 ]] || fail "--verify 2 with no Redis: exit $status, expected 1"
[[ $(field "$OUT_DIR/required.json" verify_checked) == 2 ]] || fail "--verify 2: not 2 saves checked"
[[ $(field "$OUT_DIR/required.json" verified) == 0 ]] || fail "--verify 2: saves matched without Redis"
(( $(field "$OUT_DIR/required.json" completed) > 0 )) || fail "--verify 2: no command completed"
grep -Fq 'FAILED: saves differ from the replicas' "$OUT_DIR/required.out" || fail "--verify 2: the failure does not name the check"

"$GS_REAL_BIN/gs_bot" "$@" --hostile 0 --redis "$GS_CHECK_REDIS" --verify 0 --first-player 200000 \
    --report "$OUT_DIR/skipped.json" 2>"$OUT_DIR/skipped.log" || fail "--verify 0: exit $?, expected 0"
[[ $(field "$OUT_DIR/skipped.json" verify_checked) == 0 ]] || fail "--verify 0: saves checked"
if grep -Fq 'cannot connect to redis for the check' "$OUT_DIR/skipped.log"; then
    fail "--verify 0: the bot contacted Redis"
fi
echo "test_bot_save_check: ok"
BOT
chmod +x "$fixture/bin/gs_bot"
RECONNECTS=0 MIGRATIONS=0 bash "$tool_dir/run_demo.sh" "$fixture/bin" 4 2 10 1 1
