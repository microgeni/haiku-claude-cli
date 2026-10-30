# Live prompt during a turn (async turn refactor)

Status: **foundation landed, flip not done.**

The goal is the hermes CLI's behaviour: the prompt stays fully live
while a turn runs — real line editing, history, tab completion — and
submitted lines queue up as follow-ups instead of being discarded.

`api::SendWithTools` already supports this; `chat_session.cpp` runs it
on a worker thread for the GUI. The work is entirely in the terminal
front-end.

## The key design decision

The obvious approach — let libedit and the worker both use the tty —
is what makes this hard, and it is not necessary.

**The REPL thread stays the only tty reader.** A worker that needs
something done on the terminal posts a closure through `owner_relay`
and blocks; the REPL thread runs it from `raw_getc_or_wake()`, where it
already owns the terminal. Nothing is stolen, and the in-progress line
is parked and restored around the work rather than discarded.

This is why the permission prompt — the part that looked like the
blocker — is now ordinary producer/consumer code.

### Why not `rl_event_hook`

`repl.cpp` forbids it explicitly: setting `rl_event_hook` makes Haiku's
libedit replace `EL_GETCFN`, which breaks the custom getc the whole
input layer depends on. `raw_getc_or_wake()`'s wake-pipe branch is the
service point. `repl::WakeReadMessage()` kicks it from another thread.

## What has landed

| Piece | Where | State |
|---|---|---|
| Work hand-off to the owning thread | `src/owner_relay.{h,cpp}` | done, 8 tests |
| Terminal write serialisation | `tui::OutputLock` | done, held by `TerminalSink`'s 6 write paths and `SetStatusBar` |
| Multi-message FIFO | `src/turn_queue.{h,cpp}` | done, order tested |
| Permission prompt via the relay | `TerminalSink::AskPermission` | done, inert — `IsOwnerThread()` short-circuits while turns are synchronous |
| Service point + line parking | `raw_getc_or_wake()` | done |
| Status row: draft + `N queued` | `cli_layout::StatusRow` | done |

All of it is inert: turns still run synchronously, so `RunOnOwner()`
runs inline and behaviour is unchanged.

## What is left: the flip

### 1. The missing primitive

`readline()` only returns on Enter or EOF, so when a worker finishes
the REPL thread must be made to return from a blocked read **without
losing the half-typed line**.

Add to `repl`:

```cpp
// Park the in-progress line, make a blocked ReadMessage() return
// immediately, and report the parked text so the caller can put it
// back with RestoreInput(). Safe to call from any thread.
void AbortReadMessage();
bool ConsumeAbort(std::string& parkedLine);
```

Implementation follows `BlockStdin()`'s existing trick: stash
`rl_line_buffer`, `RequestClearEditBuffer()`, write a CR into the
block pipe so `readline()` returns empty. The caller distinguishes
"aborted" from "user pressed Enter on an empty line" via
`ConsumeAbort()`.

This is the one genuinely unknown piece. It cannot be unit-tested (it
needs a tty), so it wants careful manual testing on hardware before
anything depends on it.

### 2. Restructure the REPL loop

`session.cpp`'s loop currently reads a line, dispatches, then calls
`run_turn()` which blocks. It becomes:

```
while (true) {
    read a line                       // may return early: turn finished
    if (aborted because turn finished) { finish_turn(); restore parked; continue; }
    if (a turn is in flight)          { turn_queue::Enqueue(line); continue; }
    ...slash commands, path drops, etc. unchanged...
    start_turn(line);                 // spawn worker, do not block
}
```

`run_turn()` splits into `start_turn()` (spawn) and `finish_turn()`
(join, then the existing bookkeeping — token accounting, history save,
auto-compact, notify, `Stop` hook). Keep the bookkeeping byte-identical
and only move *when* it runs.

### 3. Esc / Ctrl+X during a turn

`EscInterruptGuard` puts the tty in raw mode and reads it on a
background thread. With the prompt live that is a **second reader** and
must not run. Disable it on this path and handle both keys in
`bracketed_getc()` instead, which is the pattern already used for
Ctrl+J and Ctrl+G (Haiku's libedit ignores `rl_set_key` for bare
control bytes once a custom `rl_getc_function` is installed).

### 4. Residual risk to settle

libedit redraws its row on every keystroke and does **not** take
`tui::OutputLock`. Streamed output does. So there is still an
unsynchronised writer. Mitigations, in order of preference:

1. Have the worker write only inside the scroll region and always
   restore the cursor (`PositionCursorForChat` / `ForInput`) — the
   fixed frame was designed for exactly this split.
2. If garbling still shows, drive libedit's redraw through the lock by
   repainting the input row from the locked path rather than letting
   libedit do it.

Worth a deliberate look on hardware: the failure mode is cosmetic, but
it is in the main output path.

## Suggested order

1. `AbortReadMessage()` + manual test that a blocked prompt returns and
   the typed line comes back.
2. Esc/Ctrl+X move; verify cancelling a turn still works.
3. Split `run_turn`; flip to a worker.
4. Soak test: long turn with several tool calls, typing and submitting
   throughout, plus a permission prompt mid-draft.

Step 1 is the gate. If parking and restoring the line proves unreliable
on Haiku's libedit, the fallback is option **A** from the original
discussion — a hand-rolled editable draft at the input row — which
reuses the FIFO and the status-row work already landed.
