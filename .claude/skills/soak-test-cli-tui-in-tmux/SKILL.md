---
name: soak-test-cli-tui-in-tmux
description: Drive the interactive CLI in tmux to test TUI behaviour
---

# Soak-test the interactive CLI's terminal UI through tmux

## When to use

- Asked to "soak", "try for real" or "check on hardware" anything the CLI
  paints or reads while a turn runs: the live prompt, the fixed frame,
  queued messages, Esc / Ctrl+X, the permission menu, cursor visibility,
  exit teardown.
- Unit tests for the pure state (`draft_editor_test`, `turn_queue_test`,
  `cli_layout_test`) are green and the open question is what the screen
  actually shows.
- After changing `repl.cpp`, `api.cpp`'s `EscInterruptGuard`, `tui.cpp`'s
  frame or `session.cpp`'s loop, to re-check the behaviour end to end.

It spends real API turns on the logged-in profile.

## 1. Preflight: what a second instance will touch

Another CLI or the GUI is usually live on the same profile. Check before
launching:

```sh
ps | grep -i '[c]laude'                      # who else is on the profile
make 2>&1 | grep -E 'error|warning'; make | tail -1   # build is current
grep -n 'off by default' src/session.cpp     # Telegram bridge needs /remote-control
```

Read `config.json` with secrets redacted and note `cli_layout`,
`allow_destructive_tools` and `notify`. The layout you soak is the one in
that file; there is no flag or environment override. Report the other
layout as not covered.

Record a baseline so side effects can be proved absent afterwards:

```sh
C=$HOME/config/settings/claude-cli
ls -1 $C/skills > /tmp/soak/before_skills.txt
ls -la $C/history.json > /tmp/soak/before_history.txt
```

## 2. Start it isolated

```sh
mkdir -p /tmp/soak/work
tmux new-session -d -s soak -x 120 -y 40 -c /tmp/soak/work \
    "$PWD/build/claude -r soakname"
```

- `-r NAME` saves to `history-NAME.json`, leaving `history.json` (the
  other live session's file) alone.
- An empty working directory keeps the project `CLAUDE.md` and project
  skills out of the prompt.
- Keep every turn **under 10 tool rounds**, or the post-turn skill review
  fires and may write a skill from the soak.
- Never copy `credentials.json` into a second config dir to get a
  different layout or permission mode.

With a 40-row pane the input row is line 38, the rules are lines 37 and
39, the status row is line 40.

## 3. Drive and observe

```sh
tmux send-keys -t soak -l 'literal text'      # typed text, UTF-8 safe
tmux send-keys -t soak Enter                  # also Tab Left Home End BSpace Escape C-u C-w C-x C-j
tmux capture-pane -t soak -p                  # the visible screen
tmux capture-pane -t soak -p -e               # with SGR, to see the reverse-video caret
tmux capture-pane -t soak -p -S -1900         # scrollback, to check a whole stream
tmux display-message -t soak -p '#{cursor_x},#{cursor_y},vis=#{cursor_flag}'
```

`cursor_flag` is the turn detector: `vis=0` while the guard owns the
cursor, `vis=1` once the prompt is back.

Make turns long and predictable with tool sleeps, and ask for countable
output so loss or corruption is detectable:

- `Call Bash once: sleep 8; echo a-marker  - then reply with exactly: A-DONE`
- `Print integers 1 to 400 one per line, call Bash: sleep 10; echo mid, then print 401 to 800.`

Then check the scrollback is exactly the expected sequence, and that no
row of the scroll region holds anything else.

Put the timing-sensitive part in a Python driver that calls tmux, and run
it in the background, polling its log — a driver that outlives the tool's
time limit is killed mid-scenario and leaves the turn running:

```sh
(nohup python3 /tmp/soak/s1.py > /tmp/soak/s1.log 2>&1 &); sleep 45; cat /tmp/soak/s1.log
```

Have the driver print one `PASS`/`FAIL` line per expectation with the
observed value, so a failure is readable without re-running.

## 4. The permission menu

`tmux send-keys` does drive `tui::SelectOption`, between turns and during
one. A session that starts in ludicrous mode (`allow_destructive_tools`)
never shows the menu, so switch this session — not the config — to normal
mode first:

```sh
tmux send-keys -t soak -l '/ludicrous'; tmux send-keys -t soak Enter
tmux send-keys -t soak Down; tmux send-keys -t soak Enter     # "Normal mode"
```

The status row loses its `LUDICROUS` badge. From then on a Bash call
raises the menu mid-turn: `Enter` answers "Yes", `Tab` is "amend" (cancel
and get the prompt back), `Escape` cancels.

- Detect the menu by its hint line (`Tab: amend`), not by the question:
  `Do you want to proceed with Bash?` stays on screen, with `→ Yes`
  appended, after it is answered.
- You are approving a tool call on the user's behalf. Only ever ask for
  commands you wrote yourself and that change nothing (`sleep`, `echo`).

## 5. Assert on the screen and the history, not on bytes

- Input row text: line 38 of `capture-pane -p`.
- What was really sent: the user messages in
  `~/config/settings/claude-cli/history-NAME.json`. A queued message that
  looks right on screen can still arrive truncated.
- A notice the code prints: search every capture *and* the scrollback. If
  it is in neither, it was drawn outside the scroll region and erased
  (see `debug-invisible-terminal-output`).

## 6. Mistakes that invalidate a run

- **Matching stale screen content.** "Streaming has begun" tested against
  text left by the previous turn fires at once. Use a marker unique to
  this turn, or wait for `vis=0` first.
- **A turn shorter than the typing.** If the stream ends first, the rest
  of the keystrokes go to the idle prompt and the driver may submit a
  fragment as a new turn. Size the turn to the script, and read the
  history afterwards to confirm what was sent.
- **One sample at an edge.** A single capture taken the instant an event
  appears can land in the hand-over between two turns, where the input
  row is briefly blank. Sample in a loop and print the timeline of
  distinct values before concluding something was lost.
- **Clearing a multi-line prompt with Ctrl+U.** It clears only the
  current line; the lines above are already accepted, and the next Enter
  submits them as a turn.
- **Typing a slash command during a turn.** It goes to the live prompt
  and is queued, then runs when the turn ends — possibly opening a menu
  the driver is not expecting.

Typing in the first 100 ms after Enter and typing across the end of a
turn are worth doing on purpose: those are the two edges where input
changes hands.

## 7. Exit and clean up

```sh
tmux set-option -t soak remain-on-exit on     # keep the dead pane readable
tmux send-keys -t soak -l '/exit'; tmux send-keys -t soak Enter
tmux display-message -t soak -p '#{pane_dead_status} #{cursor_flag} #{scroll_region_upper}-#{scroll_region_lower}'
tmux kill-session -t soak
rm -f $C/history-soakname.json
ls -1 $C/skills | diff - /tmp/soak/before_skills.txt
ls -la $C/history.json; cat /tmp/soak/before_history.txt
```

Exit status 0, `cursor_flag` 1 and a scroll region spanning the whole pane
mean the teardown restored the terminal. What remains in the profile is
the soak's prompts in `repl_history`, plus log and token-stat entries —
say so in the report.

## Reporting

State the emulator (tmux, not Haiku's Terminal), the pane size, the
layout, the commit the binary was built from, and the scenarios that were
not run. A soak that passes in one layout under one emulator has not
shown the other.
