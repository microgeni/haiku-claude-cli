# Live prompt during a turn (async turn refactor)

Status: **foundation landed, flip not done.**

The goal is the hermes CLI's behaviour: the prompt stays fully live
while a turn runs — real line editing, history, tab completion — and
submitted lines queue up as follow-ups instead of being discarded.

`api::SendWithTools` already supports this; `chat_session.cpp` runs it
on a worker thread for the GUI. The work is entirely in the terminal
front-end.

## This has been tried before, and reverted

**Read this first.** `git show e502699` —
*"refactor: run REPL turns synchronously; remove type-ahead worker"*:

> Removes the LocalWorker background thread, the cout-interceptor/flush-timer
> output buffering, and the type-ahead input queue. [...] This drops ~700
> lines of concurrency plumbing and **fixes the multiline edit glitches that
> stemmed from the flush timer and cout interceptor racing with libedit while
> the user typed.**

So v1.6.3 shipped `LocalWorker`, v1.4 shipped type-ahead with a queue and
`[queued: …]` notices (see ROADMAP "True async input"), and all of it was
deleted. `tests/local_worker_test.sh` S4 and S5 exist to stop it being
reintroduced casually — S5 greps `session.cpp` for `std::thread`.

**The failure mode was not the permission menu. It was output machinery
racing libedit while the user typed.** That is the same risk listed under
"Residual risk" below, and it is the thing that actually has to be solved
before any of this is worth attempting again. Do not re-plan around the
permission hand-off and assume the rest follows; that was my error.

What is different now, and might be enough:

- `tui::OutputLock` serialises writes. The reverted version had no lock —
  it had a cout interceptor and a flush timer, which is a different and
  worse design: it buffered and re-emitted output on a timer, so writes
  landed at unpredictable moments relative to libedit's redraw.
- No cout interception and no flush timer at all in the current design.
  Streamed text goes straight out under the lock.
- The fixed-bottom frame now exists (DECSTBM), so the input row is
  outside the scroll region. The reverted attempt predates some of that.

What is still unsolved: **libedit redraws its own row and does not take
`OutputLock`.** Until that is addressed the core race is still present,
just narrower. Any new attempt should start there, not with the worker.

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

Given the history above, the order is **not** "flip the worker first".

1. **Settle the libedit redraw race, before anything depends on it.**
   Either route the input-row repaint through `OutputLock` instead of
   letting libedit do it, or prove by experiment that streamed writes
   confined to the scroll region with cursor save/restore do not
   disturb a line being edited. A throwaway harness that streams text
   from a thread while libedit edits a long multi-line prompt would
   answer it in minutes, and is worth far more than any amount of
   further planning.
2. Only if (1) is clean: `repl::RequestAbort()`/`ConsumeAbort()` are
   already in place — manually verify a blocked prompt returns and the
   typed line comes back.
3. Esc/Ctrl+X handling (the guard must not run; see above).
4. Split `run_turn`; flip to a worker behind an opt-in config flag.
5. Soak test: long turn with several tool calls, typing and submitting
   throughout, plus a permission prompt mid-draft, and specifically a
   **multi-line** prompt being edited while output streams — that is
   what broke last time.

If (1) cannot be made clean, the honest answer is that option **A** from
the original discussion is the right design for this front-end: a
hand-rolled editable draft at the input row, painted only from the
locked path, with no libedit involvement during a turn. It reuses the
FIFO, the relay and the status-row work already landed.
