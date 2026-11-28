#!/usr/bin/env bash
# An unavailable verification endpoint must fail a requested check. An explicitly
# disabled check can run the same game traffic without accessing the store.
set -euo pipefail
export GS_REAL_BIN=$1
tool_dir=$(cd "$(dirname "$0")" && pwd)
fixture=$(mktemp -d)
trap 'rm -rf "$fixture"' EXIT
mkdir "$fixture/bin"
ln -s "$GS_REAL_BIN/gs_logic" "$fixture/bin/gs_logic"
ln -s "$GS_REAL_BIN/gs_gateway" "$fixture/bin/gs_gateway"
export OUT_DIR="$fixture/out"
cat >"$fixture/bin/gs_bot" <<'BOT'
#!/usr/bin/env bash
set -euo pipefail
status=0
"$GS_REAL_BIN/gs_bot" "$@" --hostile 0 --redis invalid-address --verify 2 \
    --report "$OUT_DIR/required.json" || status=$?
test "$status" -eq 1
grep -Eq '"verify_expected":2[,}]' "$OUT_DIR/required.json"
grep -Eq '"verify_checked":0[,}]' "$OUT_DIR/required.json"
grep -Eq '"completed":[1-9][0-9]*[,}]' "$OUT_DIR/required.json"

"$GS_REAL_BIN/gs_bot" "$@" --hostile 0 --redis invalid-address --verify 0 --first-player 200000 \
    --report "$OUT_DIR/skipped.json" 2>"$OUT_DIR/skipped.log"
grep -Eq '"verify_expected":0[,}]' "$OUT_DIR/skipped.json"
if grep -Fq 'cannot connect to redis for the check' "$OUT_DIR/skipped.log"; then
    echo "The bot accessed Redis with verification disabled" >&2
    exit 1
fi
BOT
chmod +x "$fixture/bin/gs_bot"
RECONNECTS=0 MIGRATIONS=0 bash "$tool_dir/run_demo.sh" "$fixture/bin" 4 1 10 1 1
