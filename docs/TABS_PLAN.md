# Tabbed Sessions — Design & Implementation Plan

Status: **design agreed, not started** (all §11 questions resolved)
Target: `claude-gui` (the BeAPI front-end), no CLI impact.

Goal: one tab per conversation inside a `ChatWindow`, using the same
`GTabView` widget family that Genio and WebPositive2 use — with
draggable/reorderable tabs, a per-tab session settings dialog, an
auto-hiding tab bar, and (later) detach/attach between windows.


## 1. Summary of the problem

The tab widget is the easy part. It already exists, is MIT licensed, and
is vendored in the WebPositive2 tree next door.

The hard part is that `ChatWindow` and parts of the core assume **one
conversation per process**:

* `src/chat_window.cpp` is 3 354 lines mixing window chrome, the view
  tree, the conversation model, and the worker thread. Reference counts
  inside `src/chat_window*.cpp`: `fInput` 58, `fOutput` 57, `fMessages`
  32, `fWorker` 29.
* Several pieces of genuinely process-global state would be shared by
  every tab (cancellation flag, todo list, plan mode, tool sandbox root).

So the work splits into a large but mechanical refactor (§3), a
de-globalisation pass (§4), and only then the tab UI itself (§5–§7).


## 2. What we can reuse

### 2.1 The widget

From `/Data/Code/Projects/Webpositive2` (Andrea Anzani, MIT):

```
GTab.cpp / GTab.h              — a single tab (drag source + drop zone)
GTabView.cpp / GTabView.h      — tab strip + BCardView content stack
TabsContainer.cpp / .h         — tab ordering, selection, scroll
TabButtons.h                   — scroll/menu buttons
Draggable.h                    — drag helper base
```

WP2's copy is **newer** than the Genio checkout at
`/Data/Code/Others/Genio/src/helpers/gtab/` — it adds `button_width`
support, `TabWidth()`, and `EnsureSelectedIsDisplayed()`. Vendor the WP2
copy into `src/gtab/`.

Free out of the box:

* Drag-to-reorder within a window (`TabsContainer::OnDropTab` →
  `GTabView::MoveTabs`).
* Per-tab close buttons, overflow scroll buttons, tab menu button.
* A drop zone on the **content area**, not just the strip
  (`CardViewDropZone::OnDropMessage`, `GTabView.cpp:51`) — this matters
  for §7 and §6.

### 2.2 The integration template

`BrowserTabView` in `WebPositive2/BrowserWindow.{h,cpp}` is a working
example of subclassing `GTabView` and forwarding `OnTabSelected` /
`OnTabRemoved` to the owning window. Follow its shape.

### 2.3 Things already in our tree that help

* `session_store::SessionSettings { model, systemPrompt, workingDir,
  maxTokens }` already exists and is already persisted per `.session`
  file. Per-tab settings are already modelled — they just live on the
  window today.
* `SettingsDialog` is already decoupled from `ChatWindow`: it talks to a
  generic `BWindow*` parent plus shared `gui::MSG_*` codes.
* `gui::GuiSink` already marshals every worker event through a
  `BMessenger`. This is the hinge that makes background-tab streaming
  and detach work (§3.2).
* The Telegram `SessionRegistry` already registers one entry per window.


## 3. The refactor: split `ChatWindow` three ways

### 3.1 New types

| Type | Kind | Owns |
|---|---|---|
| `ChatSession` | plain C++, no BView | auth, model, maxTokens, systemPrompt, **workingDir**, `fMessages`, token counters, turn count, conversation topic, session path, worker thread, `GuiSink`, pending images, per-session cancel flag, Telegram registry id |
| `ChatTabView` | `BView` (and therefore a `BHandler`) | output `BTextView`, scroll view, welcome view, token bar, spinner strip, jump-to-bottom button, input pane, find bar, zoom state, code-block streaming state, md renderer + code styler |
| `ChatWindow` | `BWindow` | menu bar, `ClaudeTabView`, app-global prefs, dispatch to the front tab |

`ChatSession` owns the model; `ChatTabView` owns the pixels; the window
owns the chrome. A tab is the pair (`ChatSession`, `ChatTabView`).

### 3.2 The one critical change

Today (`src/chat_window.cpp:2427`):

```cpp
fSink = new gui::GuiSink(BMessenger(this));   // 'this' == the window
```

becomes a messenger targeting **the tab view's handler**:

```cpp
fSink = new gui::GuiSink(BMessenger(tabView));
```

and every `MSG_CHUNK` / `MSG_THINKING` / `MSG_TOOL_*` / `MSG_DONE`
handler moves out of `ChatWindow::MessageReceived` into
`ChatTabView::MessageReceived`. Only genuinely window-global messages
(menu commands, prefs, quit) stay on the window.

This single change buys three things at once:

1. Background tabs keep streaming while you look at another tab.
2. Routing is automatic — no "which tab did this chunk belong to?" logic.
3. Detach becomes nearly free, because the `BHandler` travels with the
   view (§7).

`BMessenger(BHandler*)` requires the handler be attached to a looper, so
construct the sink only after the tab view is added to the card view.

### 3.3 Effort

~2 000 lines touched, no user-visible payoff. This is the phase that
decides whether the project goes well. Resist the temptation to hang
tabs off the existing monolith instead.


## 4. Process-global state that must become per-session

All four verified in the current tree:

| Global | Location | Symptom if left alone |
|---|---|---|
| `extern volatile sig_atomic_t g_interrupted` | `src/api.h:160` | **Stop in one tab cancels every running tab.** |
| `std::vector<Todo> g_todos` | `src/tools.cpp:535` | All tabs share one TodoWrite list. |
| `api::g_plan_mode` (atomic) | used `src/tools.cpp:594` | Plan mode is all-or-nothing across tabs. |
| `path_inside_cwd()` uses `getcwd()` | `src/tools.cpp:147` | **Per-tab working directory is a lie** — the tool sandbox is anchored to the process cwd, and `main.cpp` `chdir()`s. Two tabs with different workdirs share one sandbox root. |

The last one is the most important, because per-tab working directory is
a headline feature of this change. Tool execution must take an explicit
workdir from `ChatSession` rather than reading the process cwd.

The cancel flag should become a per-session `std::atomic<bool>` passed
into `api::SendWithTools`, not a file-scope global.

**Status: all four done** (phase 2). The shape that emerged:

| Global | Replacement |
|---|---|
| `g_interrupted` | `api::ScopedCancelFlag` + `Interrupted()` — thread-local, falls back to the global so the CLI is unchanged |
| `g_todos` | `tools::Context::todos`, owned by `ChatSession` |
| `g_plan_mode` | `api::ScopedPlanMode` + `PlanModeActive()` |
| tool cwd | `tools::Context::workingDir` + `RootDir()`/`ResolvePath()`; forked tools `chdir()` in the child |

Two of these were live bugs in the single-tab GUI, not just tab
blockers: the working directory set in Settings never reached tool
execution at all (the GUI never `chdir()`s, so the model was told one
directory while relative writes went to another), and `api.cpp` clears
the interrupt flag at turn start in three places, so starting a turn
could discard a pending cancel.

### 4.1 The fifth item: project context is still cwd-relative

Missed by the table above and **not yet fixed**. Project-scoped context
resolves against the process cwd, not the session's directory:

```
paths.cpp:41  ProjectMemoryPath() { return "CLAUDE.md"; }     // cwd-relative
paths.cpp:51  ProjectSkillsDir()  { return ".claude/skills"; }
paths.cpp:56  ProjectAgentsDir()  { return ".claude/agents"; }
```

Workflow state (`WorkflowDir()`) is keyed on the working directory too.
So two tabs on different projects would today share one project's
memory, skills and subagents — whichever directory the app was launched
from. This is the difference between "tabs have separate sandboxes"
(done) and "tabs are really on different projects" (not done).
**Prerequisite for §12.**

These are **not one problem but two**, and the second is bigger:

**(a) Path resolution — DONE for CLAUDE.md.** `ComposeSystemTiers`
already receives the session's `working_dir`, so
`paths::ProjectMemoryPath(root)` simply uses it. The no-argument form
stays cwd-relative, which is correct for the CLI. Each tab now sees its
own project's memory.

**(b) Shared mutable registries — NOT a path problem.** `skills::Load()`
clears and repopulates a file-scope `g_skills`; `agents::Load()` does
the same. Resolving the directory correctly is not enough, because the
registry itself is process-wide: two tabs on different projects would
overwrite each other's skill set, and — since turns can now run
concurrently — a `Load()` on one worker while another iterates is a data
race, not merely a wrong answer.

The fix is a per-session skill/agent set, reachable the same way as the
todo list: a registry owned by `ChatSession` and reached through
`tools::Context`. Until then, project skills and subagents remain
process-wide and effectively belong to whichever directory the app was
launched from. Sequenced before "projects as entities", since a project
that does not carry its own skills is not really a project.


## 5. Tab bar visibility (auto-hide at one tab)

### 5.1 Precedent

Haiku's own Terminal hides the tab bar when there is exactly one tab —
`src/apps/terminal/SmartTabView.cpp`: `DrawTabs()` (line 255) returns
early unless `CountTabs() > 1`, and lines 154–224 add/remove the bar on
the 1↔2 transition. Single-tab-no-bar is the native convention and is
our default.

### 5.2 Why it is easy for us

Terminal does it the hard way — manual geometry
(`ContainerView()->ResizeBy(0, -TabHeight())`, `MoveBy`, plus
screen-edge checks) because `BTabView` is not layout-based.

`GTabView` **is** layout-based. From `GTabView::_Init()`:

```cpp
BLayoutBuilder::Group<>(this, B_VERTICAL, 0.0f)
    .AddGroup(B_HORIZONTAL, 0.0f)      // ← the tab strip (item 0)
        .Add(fScrollLeftTabButton)
        .Add(fTabsContainer)
        ...
    .End()
    .Add(fCardView)                     // ← the content
    .AddGlue(0);
```

The strip is one layout item; hiding it lets `BGroupLayout` collapse and
reflow by itself. No geometry math, no screen-edge cases.

### 5.3 Implementation

Preferred: **patch the vendored `GTabView`** (≈10 lines) — **decided**.
Keep the strip's `BLayoutItem*` in `_Init()` and expose:

```cpp
// GTabView.h
void SetTabBarVisible(bool visible);
bool IsTabBarVisible() const;

private:
    BLayoutItem* fTabStripItem = nullptr;   // set in _Init()
```

```cpp
// GTabView.cpp
void
GTabView::SetTabBarVisible(bool visible)
{
    if (fTabStripItem != nullptr && fTabStripItem->IsVisible() != visible)
        fTabStripItem->SetVisible(visible);
}
```

This is upstreamable to Genio/Anzani and would benefit WP2 too. Mark it
clearly as a local patch in `src/gtab/README.md` so the divergence from
upstream is tracked.

Alternative (zero-diff, **rejected**): from our subclass call
`GroupLayout()->ItemAt(0)->SetVisible(v)`. Works today but breaks
silently if upstream ever reorders that builder — a silent breakage on a
future vendor re-sync is worse than a small, legible divergence.

Hook it from our subclass:

```cpp
void ClaudeTabView::OnTabAdded(GTab*, BView*)  { _UpdateTabBarVisibility(); }
void ClaudeTabView::OnTabRemoved(GTab*)        { _UpdateTabBarVisibility(); }

void
ClaudeTabView::_UpdateTabBarVisibility()
{
    const bool show = fAlwaysShowTabBar || Container()->CountTabs() > 1;
    SetTabBarVisible(show);
}
```

**No off-by-one to worry about.** `MoveTabs()`, `DestroyTabAndView()`
and WP2's `CloseTab()` all call `Container()->RemoveTab()` *before*
`OnTabRemoved()`, and `OnTabAdded()` fires after `AddTab()` — so
`CountTabs()` is already correct inside both callbacks.

### 5.4 Consequences and decisions

* **Do not grow the window when the bar appears.** Terminal does
  (`Window()->ResizeBy(0, TabHeight())`) only because it must preserve a
  whole number of character cells. Letting the transcript shrink by
  ~24 px is simpler and avoids windows jumping around — especially bad
  when a tab arrives via a cross-window drop.
* **The window title carries more weight.** With the bar hidden there is
  no visible tab label, close button, or tab menu. `_UpdateTitle()`
  should show the front tab's topic + model; `Cmd-W` becomes the primary
  close gesture.
* **Watch sticky-scroll on the 1→2 transition.** The content area
  changes height, the transcript reflows, and the scroll position can
  jump. Opening a second tab must not visibly scroll the first one.
  Explicit test case (see §9).
* **Attach still works with the bar hidden** — see §7.3.
* **Nothing to grab to detach at one tab.** Correct and intended: a lone
  tab is already "detached".

### 5.5 The "Always show tab bar" preference

A user preference, default **off** (auto-hide). **Decided.**

Haiku precedent, and the two system apps disagree on the default:

* **Terminal** hides the bar at one tab with no preference at all.
* **WebPositive** has exactly this preference —
  `kSettingsKeyShowTabsIfSinglePageOpen`, labelled *"Show tabs if only
  one page is open"* (`SettingsWindow.cpp:384`), and it defaults to
  **true** (`BrowserWindow.cpp:364`).

We take Terminal's default (auto-hide) with WebPositive's escape hatch.
Reuse WebPositive's wording where it fits — users will recognise it.

Copy one more thing from WebPositive: the preference is **applied
live**, not at next launch. `BrowserWindow.cpp:1173` handles the
settings-changed message and re-lays out immediately
(`fShowTabsIfSinglePageOpen || fTabManager->CountTabs() > 1`,
line 1894). Toggling ours must do the same.

Important scoping note: this is an **application-global** preference,
not per-session. It belongs with the existing global GUI prefs
(`_LoadGuiPrefs` / `_SaveGuiPrefs` in `src/chat_window_prefs.cpp`),
alongside window frame and zoom — *not* in the per-session settings
saved into `.session` files.

That makes the settings dialog two-scoped (§6.2), which needs to be
visually obvious or it will confuse people.

That makes the settings dialog two-scoped (§6.2), which needs to be
visually obvious or it will confuse people.


## 6. Per-tab session settings

### 6.1 What moves

`model`, `systemPrompt`, `workingDir`, `maxTokens` move from
`ChatWindow` members onto `ChatSession`. They are already the exact
field set of `session_store::SessionSettings`, and already saved and
restored per session file — so persistence needs no new format.

`fNotificationsEnabled` / `fNotifyMinSec` are currently per-window and
**become per-session** (decided). Rationale: a background tab finishing
a three-minute turn is exactly when a notification is wanted, and that
is a property of the work, not of the window. Two extra fields on
`ChatSession`, exposed in the "This session" half of the dialog.

### 6.3 Notification click → focus the originating tab

Requested, and fully supported by the platform. Verified mechanics:

* `BNotification` exposes `SetOnClickApp(signature)` and repeatable
  `AddOnClickArg(arg)` (`headers/os/app/Notification.h`).
* On click, `notification_server` resolves the signature via
  `be_roster->FindApp()`, builds a `B_ARGV_RECEIVED` message with
  `argv[0]` = app path plus our args, and calls `be_roster->Launch()`
  (`src/servers/notification/NotificationView.cpp:326-370`).
* `assets/claude-gui.rdef:16` already declares
  `resource app_flags B_SINGLE_LAUNCH`, so that `Launch()` delivers
  `ArgvReceived()` to the **already-running** instance instead of
  starting a second one.

Note the server adds the refs message *unconditionally* and the argv
message only when an app/file is set — so a click can deliver **both**
`B_REFS_RECEIVED` and `B_ARGV_RECEIVED`. We exploit that:

| Channel | Carries | Handles |
|---|---|---|
| `--onClickArgv` | `--focus-session <nonce>:<serial>` | warm path: app still running, focus that tab |
| `--onClickRef` | the `.session` file path (when saved) | cold path: app was quit, reopen the session |

**Identity.** Each `ChatSession` gets a monotonic `uint32` serial, never
reused within a run, plus a per-launch nonce so a stale notification
from a previous run cannot focus an unrelated tab that happens to have
the same serial. On mismatch, fall back to simply activating a window.

Reuse the same serial as the Telegram registry id (§9.5) — one identity
per session for both notification focus and `/session N` routing.

**Dedup.** Because both messages can arrive, `RefsReceived` must, for a
`.session` ref, first look for a tab already showing that path and focus
it rather than opening a duplicate. That is the correct behaviour
anyway, and it finally delivers the "double-click a `.session` file in
Tracker" case that `session_store.h` lists as future work.

**Wrapper change.** `notify::Send(title, body)` gains an optional click
target. Also worth doing at the same time: the GUI should call
`BNotification` **in-process** instead of `fork()` + `execvp("notify")`.
The fork/`setsid` dance in `notify.cpp` exists only to keep the REPL's
cbreak termios out of the dispatch — irrelevant in a GUI that already
links `libbe`. The CLI keeps the exec path. This also unlocks
`SetMessageID()`, which the `notify` CLI does **not** expose, so a tab's
new notification can replace its previous one instead of stacking.

**Dev-environment gotcha.** `B_SINGLE_LAUNCH` is keyed to the
executable, `B_EXCLUSIVE_LAUNCH` to the signature. If an installed build
is registered under the same signature while you run `build/Claude`, a
click may launch the *installed* binary. Consider `B_EXCLUSIVE_LAUNCH`,
or just be aware of it while testing.

### 6.2 Dialog shape

Recommendation: **one dialog per window, retargeted to the front tab**
on tab switch — rather than one dialog window per tab. Fewer windows,
and it reads naturally as "settings for the session I am looking at".

`SettingsDialog` already takes a generic `BWindow* parent` and posts
`gui::MSG_SETTINGS` / `gui::MSG_BROWSE_WORKDIR`. Change it to hold a
target `BMessenger` (the front tab) that can be re-pointed, and give it
two clearly separated sections:

```
┌─ This session ────────────────────────────┐
│  Model, working directory, system prompt, │
│  max tokens, notifications                │
├─ Application ─────────────────────────────┤
│  [ ] Always show tab bar                  │
└───────────────────────────────────────────┘
```

The model picker (`fModelField`, currently passed into the dialog by the
window) becomes per-tab state: keep the `BMenuField` inside the dialog
and set its marked item from the front tab's model each time it is
shown.

Entry points: File ▸ Settings (front tab), and a **tab context menu**
with "Session Settings…".


## 7. Detach / attach

### 7.1 Reorder within a window

Works today, no code needed.

### 7.2 Drag a tab between two open windows

Feasible, not free.

`tab_affinity` gates drops. WP2 deliberately uses the window pointer as
affinity to **disable** cross-window drag —
`WebPositive2/BrowserWindow.cpp:970`:

> *"Unique-per-window affinity (the window pointer) so tabs cannot yet be
> dragged BETWEEN windows — cross-window drag needs per-tab state to
> travel with the view, which is a follow-up."*

Genio uses a shared affinity only among docks **within one window**, and
its `GenioSecondaryWindow` is dead code (defined, never referenced). So
**neither app ships cross-window tab drag** — we would be first. Budget
real debugging time.

To enable: give every `ChatWindow` the *same* affinity constant (e.g.
`'CLDE'`) instead of the window pointer.

The mechanical problem: `GTabView::MoveTabs()` does
`fromView->RemoveSelf()` then re-adds into the target's card view. Across
windows that means moving a `BView` between two loopers, while the drop
handler runs in the **target** window's thread and the view belongs to
the **source** window.

Do **not** lock both windows (deadlock risk). Use an **async handoff**:

1. Target's drop handler posts "give me tab X" to the source window.
2. Source window (its own thread) detaches the view + session and posts
   them back.
3. Target adds the tab and calls `GuiSink::Retarget(newMessenger)`.

`GuiSink` needs a `Retarget(BMessenger)` guarded by a mutex, because a
`BMessenger` caches its looper and goes stale on the move.

**v1 simplification: refuse to move a tab while its turn is streaming**
(grey the tab / reject the drop). Ship that first; live re-targeting can
come later.

### 7.3 Attach into a window whose tab bar is hidden

Works, because `CardViewDropZone` (`GTabView.cpp:51`) accepts drops on
the **content area** and forwards them as
`Container()->OnDropTab(nullptr, message)` (append at end). So a
single-tab, bar-less window is still a valid drop target: drag over its
transcript and release. Without this, §5 and §7.2 would have been in
direct conflict.

### 7.4 Tear off to the desktop → new window

**This is the one real BeAPI limitation.** There is no "drag ended on
nothing" notification: a drop outside every app window goes to Tracker
(or nowhere), and the originating app is never told. The Chrome-style
drag-out gesture is therefore not directly supported.

Two options:

* **(a) Explicit commands** — tab context menu "Move to New Window" and
  "Move to Window ▸ …", plus a shortcut. Deterministic, testable, zero
  risk. **Do this first.**
* **(b) Heuristic** — in `GTab::MouseUp`, if the mouse-up point lies
  outside every Claude window's screen frame and no drop was consumed
  within ~100 ms, detach into a new window. Workable, but a race by
  construction. Polish only.


## 8. Phasing

| Phase | Content | Risk |
|---|---|---|
| 0 | Vendor `src/gtab/`, compile, no behaviour change | none |
| 1 | Split `ChatSession` / `ChatTabView` / `ChatWindow`; window hosts **exactly one** tab, bar hidden | **high** — ship and verify alone |
| 2 | De-globalise `g_interrupted`, `g_todos`, plan mode, tool cwd (§4) | high |
| 2.5a | Project memory off the cwd: `CLAUDE.md` per session (§4.1a) | low — **done** |
| 2.5b | Per-session skill/agent registries — a shared-mutable-state fix, not a path fix (§4.1b) | medium |
| 3 | N tabs: `Cmd-T`, close, `Cmd-1..9`, labels from topic, auto-hide bar + "always show" pref, restore open tabs on launch | medium |
| 4 | Per-tab settings dialog + tab context menu (§6) | low |
| 5 | Inline permission prompts + background-tab attention indicator (§9.1) + notification click-to-focus (§6.3) | medium |
| 6 | Shared affinity + async cross-window drag (§7.2) | high |
| 7 | Move-to-window commands, then drag-to-detach heuristic (§7.4) | medium |

Phase 1 has a useful property: a single-tab window with a hidden tab bar
should look **pixel-identical** to today's window. If anything looks
different after Phase 1, something is broken. That makes the big
refactor unusually easy to validate.


## 9. Hazards and loose ends

### 9.1 Blocking permission prompts

`GuiSink::AskPermission` parks the worker on a semaphore and pops a
`BAlert`. With several tabs running that is an alert storm from windows
the user is not looking at.

Replace with an **inline Allow / Deny / Always panel in that tab's
transcript**, plus an attention marker on the tab label
(`GTab::SetLabel` + colour). Better UX even at one tab.

### 9.2 Tab close is a known crash shape

WP2's own `TABCLOSE_CRASH.md` documents the failure: closing a tab while
an async client still points at it. Same class of bug here — a worker
thread streaming into a `BHandler` that is being destroyed.

**Rule: close = cancel + join the worker before the view dies.**
`QuitRequested` must also account for N running turns, not one.

#### Closing a window with several tabs — the Haiku convention

Researched, because "should we confirm?" has a clear platform answer:

* **WebPositive does not warn at all.** `BrowserWindow::QuitRequested()`
  tears every tab down and returns `true`, however many are open.
* **Terminal warns only when work would be destroyed** — not because
  tabs exist. `_CanClose()` scans for *busy processes* and stays silent
  unless it finds one; a window of ten idle tabs closes without a
  murmur.
* Terminal's warning is gated behind a boolean preference,
  `PREF_WARN_ON_EXIT`, living in **Settings** — and it is a plain
  `BAlert` with `Close` / `Cancel`, `B_WARNING_ALERT`, Escape bound to
  Cancel, titled *"Really close?"*.
* **`BAlert` has no checkbox support** (nothing in
  `headers/os/interface/Alert.h`), so an in-alert "don't ask again" is
  not the Haiku way. Apps needing controls in an alert build a custom
  `BWindow` — Genio's `QuitAlert` does this, but its checkboxes are a
  *which files to save* list, not a suppression toggle.

So the convention is: **warn only when closing destroys work in
progress, and put the suppression toggle in Settings, not in the
alert.**

That maps cleanly onto us — a "busy process" is a tab with a streaming
turn:

* No tabs streaming → close silently, whatever the tab count.
* One or more streaming → `BAlert`, *"N turns are still running. If you
  close this window, they will be cancelled."*, buttons
  `Close` / `Cancel`, Escape = Cancel, `B_WARNING_ALERT`.
* Preference in the **Application** section of Settings (§6.2):
  *"Warn when closing a window with running turns"*, default **on**.

Same logic guards closing a single streaming *tab*, mirroring how
Terminal passes an index to `_CanClose(index)` to distinguish "close
tab" from "close window" wording.

### 9.3 Memory — uncapped for now

Each tab holds a full transcript `BTextView`, an md renderer, a code
styler, and `std::vector<BView*> fCodeViews` — **every code block is its
own child `BView`**. So a long, code-heavy conversation costs view
handles, not just text bytes, and that multiplies by tab count.

**Decided: no cap in the first pass.** Measure a real ten-tab workload
before inventing a limit. Two things make this low-risk:

* The transcript is display-only. `fMessages` is the conversation
  actually sent to Claude, so trimming scrollback would never lose
  context — it is purely a display/RAM tradeoff, and can be added later
  without touching the conversation model.
* If it does bite, cap `fCodeViews` before capping text: the views are
  the expensive part. A line cap (e.g. 10 000, dropping from the top) is
  the cruder fallback.

Revisit if a heavy multi-tab session shows real pressure.

### 9.4 Prefs migration

`_SaveGuiPrefs` currently stores one window frame / zoom / model. It
becomes a window frame plus a **list of open tabs** (session path +
per-session settings) for restore-on-launch.

### 9.5 Telegram alignment (nearly free win)

`fRegistrySessionId` moves from `ChatWindow` to `ChatSession`, so the
existing per-window registration becomes per-tab and `/sessions` on the
phone lists tabs. Small change, good payoff.

### 9.6 Scope boundaries

Global: auth/credentials, "always show tab bar", "warn on close with
running turns", theme, window frame.
Per-session: model, workingDir, systemPrompt, maxTokens, notifications,
plan mode, todo list, cancel flag.

### 9.7 Window / tab commands and the last-tab rule

**Decided.**

| Gesture | Meaning | Status |
|---|---|---|
| `Cmd-N` | New **window** | already implemented (`MSG_NEW_WINDOW`, `chat_window.cpp:310`) |
| `Cmd-T` | New **tab** | new |
| `Cmd-W` | Close tab (or window at one tab) | new |
| "New Chat" | *retired* | `_NewChat()` in-place reset goes away |

Closing the last tab **closes the window**, matching WebPositive
(`B_QUIT_REQUESTED` when the last tab goes) and Terminal. Consistency
with the platform beats keeping an empty window alive — even though
`WelcomeView` already exists and would have made the "empty window with
splash" alternative cheap.

Note for the record: retiring `_NewChat()` is low-stakes because
`_SaveSession()` runs after **every completed turn**
(`chat_window.cpp:1585`), so the current in-place reset is already
non-destructive — the conversation survives on disk and in the session
list. `Cmd-T` is simply a better version of the same gesture once tabs
exist.


## 10. Test cases worth writing down

1. Single tab: window is pixel-identical to pre-tab build; no bar.
2. Open a second tab: bar appears, first tab's scroll position does not
   move (§5.4).
3. Close back to one tab: bar disappears; window does not resize.
4. "Always show tab bar" on: bar visible at one tab; survives restart.
5. Two tabs streaming concurrently: both render; Stop in tab A does not
   cancel tab B (§4).
6. Two tabs with different working directories: a tool in tab A cannot
   read outside A's workdir (§4).
7. Close a tab mid-stream: no crash, worker joined (§9.2).
8. Permission prompt in a background tab: no focus steal; tab marked.
9. Drag-reorder within a window preserves each tab's session state.
10. Drop a tab onto a bar-less single-tab window's content area (§7.3).
11. Notification from a background tab, clicked: correct window is
    activated **and** the correct tab selected — not merely the front
    tab (§6.3).
12. Same, but the app was quit in between: clicking reopens the saved
    session rather than doing nothing.
13. Same, but the tab was closed while the app kept running: click
    degrades gracefully (activate a window, no crash, no wrong tab).
14. Two tabs both notify: each notification focuses its own tab, and a
    tab's second notification replaces its first rather than stacking.
15. Close a window with idle tabs: no confirmation, whatever the count.
16. Close a window with a streaming turn: warning appears; Escape
    cancels the close; the preference suppresses it (§9.2).
17. Toggling "Always show tab bar" applies immediately, without a
    restart (§5.5).


## 11. Decisions

All opening questions are resolved.

| # | Question | Decision | § |
|---|---|---|---|
| 1 | Notifications per-session or per-window? | **Per-session**, with click-to-focus routing to the originating tab | §6.1, §6.3 |
| 2 | Scrollback cap? | **No cap for now** — measure a ten-tab workload first; `fCodeViews` is the expensive part | §9.3 |
| 3 | Last tab closes window, or welcome view? | **Close the window**, matching WebPositive and Terminal. Confirmation only when turns are running, gated by a Settings preference (Haiku convention — no in-alert checkbox) | §9.2, §9.7 |
| 4 | What does "New Chat" mean? | `Cmd-N` = new window (exists), `Cmd-T` = new tab, retire `_NewChat()` | §9.7 |
| 5 | Patch `GTabView` or zero-diff hack? | **Patch it**, track the diff in `src/gtab/README.md`, offer upstream | §5.3 |

Remaining unknowns are empirical rather than design choices — chiefly
whether cross-window drag (§7.2) behaves under a real async handoff, and
whether memory pressure (§9.3) ever justifies a cap.

One later decision reopened part of this: §12 replaces the
"working directory is just another per-session setting" assumption with
a project model, which changes what a tab *is* bound to. Decisions 1–5
above still stand.


## 12. Projects (supersedes the single-workdir model)

Added after phases 1–2 landed. The original plan treated the working
directory as one more per-session setting. The better model — and the
one we are building — is that a **project** is a first-class thing and a
tab is bound to one.

### 12.1 The rule: hybrid inheritance

A new tab inherits the current tab's project; any tab can be re-pointed
afterwards.

Considered and rejected:

- **Window = project, tabs = conversations in it** (the VS Code model).
  Simpler, and the title bar answers "which project am I in", but it
  forbids the thing that motivated this: two projects open side by side
  in one window.
- **Every tab independently chosen at creation.** Maximum flexibility,
  but it makes the common case (several conversations about one project)
  needlessly laborious.

The hybrid gives the window-as-project feel by default without enforcing
it. A window naturally ends up single-project unless you deliberately
mix.

Nothing in the engine blocks this: after phase 2 the sandbox root,
todos, plan mode and cancellation are all per-`ChatSession`, and each
tab owns one. Two tabs on different projects already execute correctly
in parallel, including concurrent turns. What is missing is §4.1, plus
UI.

### 12.2 What a project is

Minimally a **name** and a **root directory**. Later, optionally: a
default model, a system prompt, its own skills/agents directories
(§4.1 makes these follow the root automatically).

Persistence: sessions gain a `claude:project` BFS attribute, indexed, so
the session browser can filter by project with an O(1) query. This is
the kind of thing BFS is genuinely good at and costs almost nothing.

### 12.3 Working-directory precedence

Already implemented, in exactly one place — `config::ResolveWorkingDir`:

1. the session's own directory (Settings, a restored `.session`, or
   launch-scoped `-w` / `CLAUDE_WORKING_DIR` / Genio's `working_dir`)
2. the app-wide default project directory
3. empty → process cwd (what the CLI wants; it `chdir()`s at startup)

`ChatSession::EffectiveWorkingDir()` is the single source of truth and
feeds **both** `config::ComposeSystem` and `tools::Context` from one
call. Resolving them separately is how the model gets told one directory
while its tools use another; test S14 pins it.

The session *name* deliberately plays no part. Deriving a directory from
it would mean renaming a conversation moved its sandbox, and a directory
per conversation is the wrong default when tabs on one project is the
common case.

NOTE: the current `File ▸ Project Directory…` is an app-wide *default
for new tabs*, not "the current project". Once projects are entities the
label should say so.

### 12.4 Telling tabs apart

Two channels, deliberately redundant:

- **Text (authoritative).** Project name in the tab label when the
  window holds more than one project; always in the tooltip. The window
  title shows the project when all tabs agree, which covers the common
  single-project case with no tab chrome at all.
- **Colour (fast).** A thin accent stripe or dot — not a full tint,
  which would fight the active/inactive tab shading and the user's
  theme. Hue derived deterministically from the project root path, with
  saturation and lightness taken from the theme, so a project looks the
  same on every launch with zero configuration and cannot clash. Manual
  override later if wanted.

Colour must never be the *only* signal (~8% of men have some colour
vision deficiency), and must not also encode turn status — the spinner
strip and token bar already do that, and a channel that means two things
means nothing.

Draw the accent whenever a tab has a project, but only add the project
name to the label when the window is mixed. An accent that appeared only
in mixed windows would make every tab reflow the moment one was dragged
in.

**No new vendored patch is needed.** `GTab` already exposes virtual
`DrawTab`/`DrawBackground`/`DrawContents`/`DrawLabel`, and `GTabView`
has a virtual `CreateTabView` factory, so `ClaudeTabView` returns a
`ProjectTab` subclass. Both `CreateTabView` overloads (label and clone)
must be overridden, or a dragged tab is recreated as a plain `GTab` and
silently loses its accent.

### 12.5 Sequencing

Projects come *after* tabs, not before:

1. **Phase 3** — `Cmd-T`, with a new tab inheriting the current tab's
   directory. That is the hybrid's default behaviour and gives
   "several tabs, one project" on its own.
2. **Phase 2.5 / §4.1** — project context off the cwd. This is what
   makes multi-project *correct* rather than merely plausible.
3. **Projects as entities** — name, picker, `claude:project` attribute,
   session-browser filtering, tab accents.

Each step ships something usable, and none is wasted if the model
changes again.
