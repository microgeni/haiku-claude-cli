# Live prompt during a turn (async turn refactor)

Status: **option A shipped (2026-10-31); the flip was not built.**

What runs today is the fallback named at the end of this document: a
hand-rolled draft editor on the input row during a turn, with no libedit
involvement and no worker thread. See "What shipped: option A" below.
The rest of this document describes the larger design that was *not*
built. It is kept because the reasons in it still apply to anyone who
wants history and tab completion during a turn.

The original goal was the hermes CLI's behaviour: the prompt stays fully live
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

When this table was written all of it was inert. Since option A landed,
`tui::OutputLock`, `turn_queue` and the status-row work are live. The
relay, and everything that depends on a worker posting to it, is still
inert: turns run synchronously, so `RunOnOwner()` runs inline.

## What shipped: option A

Commits `1543eb1` (the feature), `0e94679` and `a6fb860` (fixes), all
2026-10-31.

- `EscInterruptGuard`'s existing thread feeds every byte that is not a
  lone Esc or Ctrl+X to `turn_queue::Feed`, which drives `draft_editor`.
  No second tty reader, no change of tty ownership.
- `tui::DrawDraftRow` paints the input row under `OutputLock` inside a
  balanced DECSC/DECRC pair. The caret is a reverse-video cell; the
  hardware cursor stays hidden for the whole turn
  (`tui::SetGuardOwnsCursor`).
- Enter or Tab queues the draft (at most 16 messages of 4096 bytes). The
  REPL loop takes one queued message per iteration, so order is kept.
- No history recall and no tab completion until the turn ends.

### Soak, 2026-12-06

Driven through tmux on Taurus (120x40, `cli_layout = classic`, a build of
`0b75d97`), asserting on the emulated screen and on the saved history
rather than on emitted bytes.

Held up:

- Left, Backspace, Home, End, Ctrl+E, Ctrl+W and Ctrl+U edit the draft
  correctly, including across `✓`, accented letters and double-width
  CJK.
- A 200-character draft shows a 118-column window that follows the
  cursor. It never wrapped, and the frame rules stayed intact.
- Text typed while 800 lines streamed and scrolled, and across a tool
  call, arrived in history exactly as typed. Nothing but the streamed
  output ever appeared in the scroll region, and the stream itself was
  complete and in order.
- Enter and Tab both queue; two queued messages ran in the order typed.
- Esc with a draft on the row stops the turn at once, rolls history back
  and returns a clean prompt. `/exit` restores the cursor and the full
  scroll region.

Found, and fixed the same day (see "Fixes" below):

1. A draft in progress when the turn ended was lost. Typing one sentence
   steadily across the end of a turn lost its first 60 characters.
2. The `[queued while busy]` notice was never visible: printed onto the
   fixed input row and overwritten.
3. The classic layout showed no queue count, so after Enter the row
   emptied with no sign that anything was queued.
4. Input arriving within about 0.1 s of Enter was dropped.
5. Ctrl+X did not restore the cancelled prompt.
6. Non-ASCII typed at the idle prompt was dropped.

### Fixes, 2026-12-06

- **1, the draft.** `turn_queue::End()` keeps an unfinished draft
  instead of clearing it, and `Begin()` no longer clears one either. The
  REPL loop takes it with `TakeDraft()` and hands it to
  `repl::RestoreInput()` when the row goes back to libedit; when a queued
  message starts the next turn instead, it simply stays for that turn's
  live prompt. The collector also stays open for the whole of `run_turn`
  rather than only `RunTurn()`, and on the way out
  `repl::TakePendingInput()` collects the keys typed while the
  bookkeeping ran and feeds them to the draft. That replaced a
  `DrainStaleInput()`; terminal reports are stripped first, which was the
  drain's real purpose. Ctrl+X is the one exit that drops the draft: the
  cancelled prompt takes the row. Esc, which in the soak above returned a
  clean prompt, now returns one with the draft in it.
- **2 and 3, the signs.** The notice is preceded by
  `tui::PositionCursorForChat()` and flushed. The classic row carries the
  count in its right-hand label. `tui::RecomposeStatusNow()` lets the Esc
  guard's thread refresh the row when a message is queued — before, in
  both layouts, the count waited for the next streamed chunk. That makes
  the guard's thread a second caller of the recompose hook, which is safe
  only because nothing `compose_status()` reads is written while a turn
  is in flight; the comment at the hook's installation says so.
- **4, early input.** The `tcflush()` in `SendWithTools` is gone on the
  guarded path. `EscInterruptGuard::TakeEarlyInput()` reads what is
  waiting as the guard takes the tty and offers it to the draft. It is
  never treated as a cancel, and a buffer that is only Esc or Ctrl+X is
  dropped, which is the case the flush was there for.
- **5, restore.** `rl_stuff_char()` is not a queue in libedit: it inserts
  into the current line, and `readline()` empties that line as it starts.
  `RestoreInput()` now queues the text in the getc layer's replay buffer.
  It also cancels a pending `RequestClearEditBuffer()`, which a
  permission menu leaves behind and which — going by
  `raw_getc_or_wake()`; it was not tried without — would wipe the
  restored text on the first poll.
- **6, non-ASCII.** Not tmux, and worse than dropped: with no
  `setlocale()` anywhere, libedit ran each byte above 0x7F as a Meta
  command. `repl::Init()` sets a UTF-8 `LC_CTYPE` before libedit
  initialises, and `bracketed_getc()` returns whole code points
  (`utf8_input::Assembler`).

Verified by re-running the soak on the fixed build: every finding above,
plus a multi-line prompt restored by Ctrl+X, a draft held across two
queued turns, and — new — a permission prompt arriving mid-draft. That
last one turned out to be reachable: `tmux send-keys` does drive
`tui::SelectOption`, between turns and during one, contrary to the note
in `tui.cpp` and `tests/MENU_SMOKE.md`. The draft stayed on the row
beside the menu, typing resumed on it afterwards, and both Ctrl+X and the
menu's "Tab: amend" restored the prompt after a turn that had a menu.

`tests/repl_input_test.sh` covers 5, 6 and `TakePendingInput()` on a PTY
against the real `repl.o`, and fails on the previous `repl.cpp`. The
draft carry-over and `utf8_input` have unit tests. The screen-level
behaviour — the notice, the count, early input — is covered by the soak
only.

Still open:

- Between a turn and a queued one the carried draft blinks off the row
  for about 0.1 s. It is not lost; the row is simply unowned until the
  next turn opens.
- Keys typed in the hand-back gap may also be echoed by the tty, which is
  in its ordinary mode there. None showed in the captured transcripts,
  but it was not provoked; a slow Stop hook would be the way to see it.
- Not covered: the modern layout (the soak machine is configured for
  classic), a terminal resize during a turn, and Haiku's own Terminal —
  tmux was the emulator throughout.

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

Option A is what shipped. Nothing here records step 1 having been tried,
so treat the feasibility of the flip as still open rather than as ruled
out.
