---
name: debug-invisible-terminal-output
description: Output is emitted but never visible in the terminal UI
---

# Debugging output that is emitted but never visible

## When to use

A feature in the CLI writes text to the terminal and the user sees nothing,
or sees blank lines. Typical symptoms:

- "the reply/notice never appears" but the data provably reached its other
  destination (history.json, a log, the phone),
- source-shaped tests (greps asserting a renderer is constructed, a lock is
  taken, a call sits in the right scope) all pass,
- the feature is written from a worker thread, or after a turn has run.

The trap: **emitted bytes are not visible text.** This project keeps a fixed
bottom frame with a DECSTBM scroll region (rows 1..N-kStatusBarRows) and
repaints rows N-2..N constantly. Anything written on or below the frame is
erased within milliseconds by `RepaintInputRow` / the next status repaint.
Nothing that greps the source, or even the output stream, can tell.

## Step 0 — do not trust a "the code never ran" conclusion

Check the side effects before theorising. If the code path also persists
something, look at the file and its mtime:

```sh
ls -la ~/config/settings/claude-cli/history.json
python3 -c "
import json; d=json.load(open('$HOME/config/settings/claude-cli/history.json'))
m=d if isinstance(d,list) else d.get('messages',[])
print('total:',len(m))
for x in m[-4:]:
    c=x.get('content')
    s=c if isinstance(c,str) else ' '.join(str(b.get('text',b.get('type'))) for b in c if isinstance(b,dict))
    print(' ',x.get('role'),'|',s[:100].replace(chr(10),' '))"
```

An mtime matching the last remote/async event proves the callback ran. If so
the bug is in *where* it drew, not *whether* it ran. (A previous session
concluded the opposite from a bad grep and lost an afternoon.)

## Step 1 — reproduce the byte sequence in isolation, on a PTY

`tui` gates its whole fixed-frame path on `isatty(stdout)`, and
`TerminalWidth()` returns 0 when stdout is redirected, so a plain
`prog > file` reproduction does not exercise the real code.

Build a small harness that replays the same calls. Link against the real
objects; stub the one libedit symbol so you do not drag in the editor:

```cpp
#include "tui.h"
#include <iostream>
#include <thread>
#include <unistd.h>
namespace repl { int RealTtyFd() { return STDOUT_FILENO; } }
```

```sh
g++ -std=c++17 -I src -o /tmp/probe /tmp/probe.cpp build/tui.o build/md_text.o
```

Undefined symbols tell you what else to link; prefer stubbing over pulling in
`repl.o` (libedit) or `config.o`.

Run it on a PTY and capture:

```python
import os, pty, subprocess, fcntl, termios, struct
master, slave = pty.openpty()
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 100, 0, 0))
env = dict(os.environ); env['TERM']='xterm-256color'; env.pop('NO_COLOR', None)
p = subprocess.Popen(['/tmp/probe'], stdin=slave, stdout=slave, stderr=slave, env=env)
os.close(slave)
out=b''
while True:
    try: d=os.read(master,4096)
    except OSError: break
    if not d: break
    out+=d
p.wait(); open('/tmp/out.bin','wb').write(out)
```

## Step 2 — replay through a screen emulator, not a grep

This is the decisive step. `grep MIRRORMARK out.bin` succeeds even when the
text is invisible.

```sh
python3 tests/vt_screen.py /tmp/out.bin
```

`tests/vt_screen.py` implements enough CUP/ED/EL/DECSTBM/DECSC/DECRC/LF to
print the visible screen with row numbers. Text on rows inside the scroll
region is real; text that vanished was overwritten.

Compare two variants of the harness — one with the cursor left where the real
code leaves it, one re-parked with `tui::PositionCursorForChat()`. If the
first shows nothing and the second shows the text, the cause is cursor
position, not rendering.

## Step 3 — fix: park the cursor immediately before drawing

Parking in a function preamble is not enough when a turn runs in between.
`api::SendWithTools` installs an Esc guard that takes the cursor over
(`tui::SetGuardOwnsCursor`), paints the draft on the input row via
`DrawDraftRow`, and emits bare `std::cout << "\n"`. On return the cursor is
routinely outside the scroll region.

Call `tui::PositionCursorForChat()` **directly before** the write. It is a
no-op when no status frame is active, so the GUI and piped output are
unaffected.

## Step 4 — leave behind a test that distinguishes the two

A grep test that passes in both the broken and fixed states is worse than no
test, because it is cited as evidence. Assert on the *emulated screen*, and
also assert the broken variant emits bytes and shows nothing — that proves
the test detects the regression:

```sh
sh tests/mirror_render_test.sh    # M1 visible, M2 emitted-but-not-visible, M3 source guard
```

Skip (exit 0), do not fail, when `python3` or `build/*.o` are missing.

## Verifying on the real binary

`make install` replaces the binary, but a long-lived process keeps the old
code. Date the process against the install before believing a test:

```sh
ps | grep "[c]laude"       # Haiku: no aux flags
ls -la /boot/system/non-packaged/bin/claude
```

If the session you are debugging *is* the process under test, a restart ends
it — hand the user the restart plus the single check to run, rather than
restarting blind.
