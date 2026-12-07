#!/bin/sh
# Behavioural test for the libedit input layer (src/repl.cpp), on a PTY.
#
# WHY THIS EXISTS: three things here were broken while every test passed,
# because the only coverage was grep over the source.
#
#   - RestoreInput() was "tested" by asserting it called rl_stuff_char() in
#     reverse order. In libedit that call inserts into the current line, which
#     readline() empties as it starts, so the restored text never appeared.
#     The greps described the bug precisely and passed.
#   - Non-ASCII typed at the prompt was dropped. libedit takes each value the
#     getc callback returns as one wide character, and in the POSIX locale it
#     ran the bytes of "é" as Meta commands instead.
#   - Keys typed between a turn ending and the prompt returning were flushed.
#
# So this runs the real repl.o under libedit, types at it, and compares what
# ReadMessage() returns byte for byte.
#
# Skips (exit 0) when the prerequisites are absent rather than failing: it
# needs python3 (pty) and the objects from a completed build.

set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1

OUT=${TMPDIR:-/tmp}/repl_input_test.$$
BIN="$OUT/probe"
OBJS="build/repl.o build/utf8_input.o build/input_sanitize.o build/owner_relay.o"

echo "=== repl input test ==="

if ! command -v python3 >/dev/null 2>&1; then
	echo "SKIP: python3 not available"; exit 0
fi
for o in $OBJS; do
	if [ ! -f "$o" ]; then
		echo "SKIP: $o missing (run make first)"; exit 0
	fi
done

mkdir -p "$OUT" || exit 1
trap 'rm -rf "$OUT"' EXIT

# shellcheck disable=SC2086
if ! g++ -std=c++17 -I src $(pkg-config --cflags libedit) -pthread \
		-o "$BIN" tests/repl_input_probe.cpp $OBJS \
		$(pkg-config --libs libedit) >"$OUT/build.log" 2>&1; then
	echo "FAIL: could not build the probe"; sed -n '1,20p' "$OUT/build.log"; exit 1
fi

# Run the probe on a PTY: wait for `ready` to appear in its output, type
# `keys`, and wait for it to exit.
cat >"$OUT/run.py" <<'PYEOF'
import os, pty, select, subprocess, sys, time, fcntl, termios, struct
probe, mode, result, ready, keys = sys.argv[1:6]
ready = ready.encode(); keys = bytes.fromhex(keys)
master, slave = pty.openpty()
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
env = dict(os.environ); env['TERM'] = 'xterm-256color'
env['LC_CTYPE'] = sys.argv[6] if len(sys.argv) > 6 else 'en_US.UTF-8'
env.pop('LC_ALL', None)
p = subprocess.Popen([probe, mode, result], stdin=slave, stdout=slave,
                     stderr=slave, env=env)
os.close(slave)
seen = b''; sent = False; deadline = time.time() + 10
while time.time() < deadline and p.poll() is None:
    r, _, _ = select.select([master], [], [], 0.05)
    if r:
        try: seen += os.read(master, 4096)
        except OSError: break
    if not sent and ready in seen:
        time.sleep(0.2)          # let libedit finish switching the tty mode
        os.write(master, keys); sent = True
if p.poll() is None:
    p.kill(); print('TIMEOUT'); sys.exit(1)
PYEOF

fails=0

# run <name> <mode> <ready-marker> <keys-as-hex> [LC_CTYPE]
run() {
	name=$1; shift
	python3 "$OUT/run.py" "$BIN" "$1" "$OUT/$name.txt" "$2" "$3" ${4+"$4"} \
		>"$OUT/$name.log" 2>&1 || echo "  (driver: $(cat "$OUT/$name.log"))"
}
field() { sed -n "s/^$2=//p" "$OUT/$1.txt" 2>/dev/null; }
hex()   { printf '%s' "$1" | od -An -tx1 | tr -d ' \n'; }
check() {
	echo "--- $1 ---"
	if [ "$2" = "$3" ]; then echo "PASS"
	else echo "FAIL: got '$2', want '$3'"; fails=$((fails + 1)); fi
}

CR=0d

# R1. Non-ASCII typed at the prompt arrives whole: 2-, 3- and 4-byte
#     characters, mixed with ASCII.
TYPED='a é ✓ 日本 😀 z'
run type type '> ' "$(hex "$TYPED")$CR"
check "R1: typed non-ASCII reaches ReadMessage byte-exact" \
	"$(field type line)" "$(hex "$TYPED")"

# R2. Editing treats a multi-byte character as one: backspace over "日"
#     must remove all three of its bytes and nothing else.
run edit type '> ' "$(hex 'aé日')7f$(hex 'b')$CR"
check "R2: backspace removes one whole character" \
	"$(field edit line)" "$(hex 'aéb')"

# R3. RestoreInput() puts text into the next prompt, editable: the "!"
#     typed afterwards lands after it.
run restore restore '> ' "$(hex '!')$CR"
check "R3: restored text is in the line that is read" \
	"$(field restore line)" "$(hex 'restored é text!')"

# R4. A restored newline becomes a continuation line, not a submit.
run restore-ml restore-ml '... ' "$CR"
check "R4: a multi-line prompt is restored as one message" \
	"$(field restore-ml line)" "$(hex 'line one
line two')"

# R5. Keys typed while nothing is reading the tty (canonical mode, no
#     newline yet) are returned, the tty mode is put back, and nothing is
#     left to be read a second time.
run pending pending 'READY' "$(hex 'gap keys')"
check "R5: TakePendingInput returns keys typed in the gap" \
	"$(field pending pending)" "$(hex 'gap keys')"
check "R5b: and leaves the tty mode as it found it" \
	"$(field pending mode_restored)" "1"
check "R5c: and leaves nothing behind" \
	"$(field pending second)" ""

# R6. With no UTF-8 locale named in the environment the input layer asks
#     for one itself, since the terminal sends UTF-8 regardless.
run posix type '> ' "$(hex 'é')$CR" POSIX
check "R6: non-ASCII still arrives when LC_CTYPE is POSIX" \
	"$(field posix line)" "$(hex 'é')"

echo
if [ "$fails" -ne 0 ]; then
	echo "=== repl input test FAILED ($fails) ==="; exit 1
fi
echo "=== repl input test passed ==="
