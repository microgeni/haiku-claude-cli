#!/bin/sh
# Behavioural test for the remote-reply mirror (Telegram -> local terminal).
#
# WHY THIS EXISTS: the grep-shaped checks in telegram_console_test.sh (T35-T37)
# all passed while the feature was completely invisible on screen. The reply was
# rendered at whatever position api::SendWithTools left the cursor; when that was
# outside the chat scroll region, CursorGuard's RepaintInputRow and the status
# repaint erased it moments later. Bytes were emitted, so nothing that greps the
# source or the stream could tell. This test emulates a screen and asserts the
# text is VISIBLE.
#
# Skips (exit 0) when the prerequisites are absent rather than failing: it needs
# python3 (pty + emulator) and the tui/md_text objects from a completed build.

set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1

PROBE_SRC=tests/mirror_render_probe.cpp
VT=tests/vt_screen.py
OUT=${TMPDIR:-/tmp}/mirror_render_test.$$
BIN="$OUT/probe"

echo "=== mirror render test ==="

if ! command -v python3 >/dev/null 2>&1; then
	echo "SKIP: python3 not available"; exit 0
fi
if [ ! -f build/tui.o ] || [ ! -f build/md_text.o ]; then
	echo "SKIP: build/tui.o or build/md_text.o missing (run make first)"; exit 0
fi

mkdir -p "$OUT" || exit 1
trap 'rm -rf "$OUT"' EXIT

if ! g++ -std=c++17 -I src -o "$BIN" "$PROBE_SRC" build/tui.o build/md_text.o \
		>"$OUT/build.log" 2>&1; then
	echo "FAIL: could not build the probe"; sed -n '1,20p' "$OUT/build.log"; exit 1
fi

# Run the probe on a PTY (tui needs isatty) and capture everything it writes.
cat >"$OUT/run.py" <<'PYEOF'
import os, pty, subprocess, fcntl, termios, struct, sys
master, slave = pty.openpty()
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 100, 0, 0))
env = dict(os.environ); env['TERM'] = 'xterm-256color'; env.pop('NO_COLOR', None)
p = subprocess.Popen([sys.argv[1], sys.argv[2]], stdin=slave, stdout=slave,
                     stderr=slave, env=env)
os.close(slave)
out = b''
while True:
    try:
        d = os.read(master, 4096)
    except OSError:
        break
    if not d:
        break
    out += d
p.wait()
open(sys.argv[3], 'wb').write(out)
PYEOF

fails=0

run_mode() {
	mode=$1
	python3 "$OUT/run.py" "$BIN" "$mode" "$OUT/$mode.bin" >/dev/null 2>&1
	python3 "$VT" "$OUT/$mode.bin" >"$OUT/$mode.screen" 2>/dev/null
}

run_mode park
run_mode nopark

# 1. The fix: the reply is visible on screen when re-parked for chat.
echo "--- M1: mirrored reply is visible on the emulated screen ---"
if grep -q MIRRORMARK "$OUT/park.screen" && grep -q "item one" "$OUT/park.screen"; then
	echo "PASS"
else
	echo "FAIL: reply not visible after re-parking"
	echo "screen was:"; sed -n '1,40p' "$OUT/park.screen"; fails=$((fails + 1))
fi

# 2. The bug it guards: without re-parking the reply is emitted but invisible.
#    Proves the test can actually detect the regression.
echo "--- M2: without re-parking the reply is emitted but NOT visible ---"
if grep -q MIRRORMARK "$OUT/nopark.bin" 2>/dev/null \
		&& ! grep -q MIRRORMARK "$OUT/nopark.screen"; then
	echo "PASS"
else
	echo "FAIL: expected bytes present but text off-screen"
	echo "screen was:"; sed -n '1,40p' "$OUT/nopark.screen"; fails=$((fails + 1))
fi

# 3. Source guard: ProcessUpdate re-parks before invoking the appender.
echo "--- M3: telegram.cpp re-parks the cursor before the appender ---"
if awk '/if \(historyAppender\) \{/,/historyAppender\(user_msg/' src/telegram.cpp \
		| grep -q "PositionCursorForChat"; then
	echo "PASS"
else
	echo "FAIL: no PositionCursorForChat() before the historyAppender call"
	fails=$((fails + 1))
fi

echo
if [ "$fails" -eq 0 ]; then
	echo "=== mirror render test passed ==="; exit 0
fi
echo "=== mirror render test FAILED ($fails) ==="; exit 1
