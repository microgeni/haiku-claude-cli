#!/usr/bin/env bash
# Functional tests for the CLI binary.
# Runs on Haiku, invoked from the project root after build.

set -euo pipefail

BIN="./build/claude"

step() { echo; echo "=== $* ==="; }
fail() { echo "FAIL: $*" >&2; exit 1; }

step "binary sanity"
[ -x "$BIN" ]                          || fail "$BIN missing or not executable"
file "$BIN" | grep -q "ELF 64-bit"     || fail "not a 64-bit ELF"
file "$BIN" | grep -q "x86-64"         || fail "not x86-64"
echo "PASS"

step "--help exits 0 and prints usage"
out=$("$BIN" --help </dev/null 2>&1) || fail "--help exited non-zero"
echo "$out" | grep -q "^Usage:"        || fail "missing Usage line"
echo "$out" | grep -q "login"          || fail "missing login command"
echo "$out" | grep -q "logout"         || fail "missing logout command"
echo "PASS"

step "no-args exits non-zero"
if "$BIN" </dev/null >/dev/null 2>&1; then
    fail "expected non-zero exit with no args"
fi
echo "PASS"

step "unauthenticated request reports missing auth"
tmphome=$(mktemp -d /tmp/claude-cli-test.XXXXXX)
trap 'rm -rf "$tmphome"' EXIT
set +e
out=$(env -u ANTHROPIC_API_KEY HOME="$tmphome" "$BIN" "hello" </dev/null 2>&1)
rc=$?
set -e
[ "$rc" -ne 0 ]                        || fail "expected non-zero exit when no auth configured"
echo "$out" | grep -qi "no authentication" || fail "error did not mention missing auth (got: $out)"
echo "PASS"

step "session state persistence tests"
bash tests/session_state_test.sh
echo "PASS"

step "telegram/console interaction tests"
bash tests/telegram_console_test.sh
echo "PASS"

step "remote-reply mirror renders visibly (VT screen emulation)"
sh tests/mirror_render_test.sh
echo "PASS"

step "libedit input layer: restore, non-ASCII, pending keys (PTY)"
sh tests/repl_input_test.sh
echo "PASS"

step "LocalWorker async-dispatch tests"
bash tests/local_worker_test.sh
echo "PASS"

step "v1.4/v1.4.1 async-feature tests"
bash tests/async_features_test.sh
echo "PASS"

step "Agent Skills + Subagents tests"
bash tests/skills_agents_test.sh
echo "PASS"

step "learning-loop tests (skill telemetry, /learn, caching, budget)"
bash tests/learning_loop_test.sh
echo "PASS"

step "config tool-permission policy tests"
bash tests/config_tool_policy_test.sh
echo "PASS"

step "GUI application resources (rdef → rc → xres)"
sh tests/gui_resources_test.sh
echo "PASS"

step "board BFS query / per-volume index"
sh tests/board_query_test.sh
echo "PASS"

echo
echo "=== all tests passed ==="
