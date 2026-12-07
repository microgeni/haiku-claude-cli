---
name: verify-gui-menu-action-via-hey
description: Drive a Claude GUI menu item over hey and assert state
---

# Verify a GUI menu action without a human at the keyboard

For changes to window chrome (menus, fullscreen, look, visibility): invoke
the **real menu item** over `hey` and assert the resulting window state.
"It compiles" is not evidence that a menu item does anything.

This proves the *action*. It cannot prove the *keyboard shortcut* — there
is no way to inject a key event, so `hey` reaches the item directly and
tells you nothing about whether the key binding fires. Say so when
reporting, and leave the key press to the user.

## 1. Get a window on screen

The dev profile has no credentials, so the GUI shows the sign-in dialog
and quits about 2 s later with status 0 — which looks exactly like "built
fine, ran, exited". A dummy key resolves auth without a single request
being sent (nothing in this procedure sends a turn):

```sh
cd /Data/Code/Projects/haiku-claude-cli
make gui
(CLAUDE_CONFIG_DIR="$HOME/config/settings/claude-cli-dev" \
 ANTHROPIC_API_KEY=sk-ant-dummy-not-used nohup ./build/Claude \
 >/tmp/gui.log 2>&1 &)
sleep 6
ps | grep '[b]uild/Claude'          # must print one line
hey Claude get Frame of Window 0    # must reply with a BRect
```

`build/Claude` is `B_SINGLE_LAUNCH`: if one is already running, a second
launch joins it and your dev profile is ignored. Check `ps` first and
quit any running instance, exactly as `make run-dev` refuses to.

## 2. The scripting path to a menu item

`BWindow` exposes a **`MenuBar`** property, and `BMenu` implements
`MenuItem` with `B_EXECUTE_PROPERTY` ("Invokes the specified menu item"),
so a submenu item is reachable by label:

```sh
hey Claude do  MenuItem "Fullscreen" of Menu "View" of MenuBar of Window 0
hey Claude get Mark of MenuItem "Fullscreen" of Menu "View" of MenuBar of Window 0
```

A successful invoke replies `"error" (B_INT32_TYPE) : 0`. Confirm the
suites yourself when something does not resolve:
`hey Claude getsuites of MenuBar of Window 0`.

Menu *structure* is checkable the same way — this is how you verify a menu
was added, moved or emptied:

```sh
hey Claude count MenuItem of MenuBar of Window 0
hey Claude get Label of MenuItem 5 of MenuBar of Window 0
hey Claude count MenuItem of Menu "Windows" of MenuBar of Window 0
```

Separators come back as `""`. Do not parse `hey`'s count reply with
`grep -o '[0-9]*' | head -1` — it prints `4 (0x00000004)` and you will
pick up digits from the hex. Read the `result` line.

## 3. What to assert for window chrome

| Claim | Query | Expected |
|---|---|---|
| covers the screen | `get Frame of Window 0` | equals `screenmode` resolution, origin 0,0 |
| borderless | `get Look of Window 0` | `19` = `B_NO_BORDER_WINDOW_LOOK` (`11` = `B_DOCUMENT_WINDOW_LOOK`, the normal state) |
| menu bar gone | `get Hidden of MenuBar of Window 0` | `TRUE` |
| no empty strip left behind | `get Frame of View 1 of Window 0` | starts at `y=0`, i.e. the layout reclaimed the bar |
| checkmark tracks state | `get Mark of MenuItem …` | matches |

A hidden view keeps its **stale** frame (`View 0` still reported
1867x45 while hidden) — read the *content* view's frame to prove the
layout collapsed the gap, never the hidden one's.

Always toggle **back** and re-assert every value. A fullscreen that cannot
restore its exact frame is a bug, and a one-way check will not see it.

## 4. Screenshots are secondary

The scripting values are the primary evidence. If you want an image,
follow `verify-screen-capture-channel` — in particular **never run a bare
`screenshot`** over a non-interactive session (it opens the GUI and can
leave orphan teams); use
`timeout -s KILL 15 screenshot -s <file>` and judge by `[ -s file ]`, never
by exit status. `hey` has **no `activate` verb**, so `-w` grabs whatever
window happens to be active.

## 5. Clean up

```sh
hey Claude quit
sleep 3
ps | grep '[b]uild/Claude' | wc -l   # 0
```

Leaving the dev GUI running makes the next `make run-dev` refuse, and the
next person's `ps` check lie.

## 6. When an instance is already running (often the USER's)

`ps | grep -c '[b]uild/Claude'` printing 1 *before* your launch means your
launch will JOIN that instance — and `hey Claude quit` would kill the
user's session. Do not. Instead use the app's own pick-up-the-new-build
path, which restores every tab:

```sh
hey Claude do MenuItem "Restart to Use New Build" of Menu "File" of MenuBar of Window 0 \
  || hey Claude do MenuItem "Restart" of Menu "File" of MenuBar of Window 0
sleep 10   # exec's the new binary, windows restore
```

(The label changes to "Restart to Use New Build" once buildwatch notices
a newer binary; try that spelling first.) Open the view you need, verify,
then CLOSE what you opened (toggle the same menu item) and leave the app
running. Confirm which project the window is on first — `get Label of
MenuItem 5 of Menu "File"` carries the project leaf.

## 7. Measuring a rendering change in pixels (A/B)

Scripting proves state; only pixels prove drawing. The pattern that has
caught real bugs (feed black-screen, zebra stripes, zoom):

1. `cp build/Claude /tmp/Claude-before-X` BEFORE rebuilding — a copy is a
   different file, free of B_SINGLE_LAUNCH, so old and new can be compared
   on the same machine.
2. Same window geometry for both runs: `hey Claude set Frame of Window 0
   to "BRect(100,80,1800,1200)"`.
3. `timeout -s KILL 15 screenshot -s /tmp/x.png` (never bare screenshot —
   see verify-screen-capture-channel).
4. Measure bands with WebPositive2's `scripts/pngpx.py`: distinct-colour
   count and dominant-colour share per region. Blank pane ≈ 2 colours /
   99.9% dominant; rendered content ≈ hundreds / ≤90%. A zoom change
   shows as dominant-share dropping (bigger glyphs cover more pixels).
5. For colour runs down a column (zebra, scroll position):
   walk `px(x, y)` vertically and print runs ≥ N px tall.

Judge by the DIFFERENCE between the two builds under identical
conditions, not by one capture "looking right" — a coarse sample on a
large window once passed a view that was genuinely black for the user.
