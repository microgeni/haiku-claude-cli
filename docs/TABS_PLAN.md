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

> **DECIDED AGAINST, and removed (user directive).** Conversations and
> tabs do **not** move between windows. §12.1 makes a window a project,
> so handing a tab to another window means re-filing a conversation under
> a different project — which this app does not do. §7.1 (reorder within
> one window) stands and is all that ships.
>
> What was built and then deleted: `File ▸ Move Tab to Window` with its
> dynamic window menu, `ClaudeTabView::DetachTab` / `AdoptTab`,
> `MSG_MOVE_TAB_TO` / `MSG_ADOPT_TAB`, `ChatWindow::_MoveFrontTabTo`,
> `ProjectLabel()`, the app-side `_RequestTabFrom` handoff, and
> `tests/unit/tab_move_test.cpp` (which pinned the BeAPI premise that a
> `BView` survives a move between windows — true, and no longer relied
> on). The rest of §7 is kept as the record of what was investigated, not
> as a plan.

### 7.1 Reorder within a window

Works today, no code needed.

### 7.2 Drag a tab between two open windows

> **Status: the move is built, the drag gesture is not.** §7.4 recommends
> the explicit commands first ("Deterministic, testable, zero risk. **Do
> this first.**"), and that is what shipped: **File ▸ Move Tab to
> Window ▸ …**, listing every other open window plus *New Window*. The
> mechanics below — detach, asynchronous handoff, re-attach — are all in
> place and are what the menu drives, so enabling the drag later is a
> matter of the shared affinity constant and the drop handler, not of
> rebuilding the move.
>
> Two things turned out better than this section assumed. `GuiSink::
> Retarget()` was **not needed**: the v1 rule "refuse to move a tab while
> its turn is streaming" means no sink exists at the moment of the move
> (`ChatSession::Join` deletes it), so there is no stale `BMessenger` to
> fix. And `ChatTabView::AttachedToWindow` already re-points the
> session's messenger, so re-attachment does the retargeting by itself.
>
> The premise — that a `BView` survives moving between two loopers — had
> no precedent in Genio or WebPositive2 to copy, so it is now pinned by
> `tests/unit/tab_move_test.cpp`: the view keeps its state,
> `AttachedToWindow` runs a second time, and the messenger taken after
> the move resolves to the *target* window's looper. Parentless in the
> gap is fine, which is what makes the asynchronous handoff legal.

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

#### Lifecycle invariants (the last-tab crash)

> **Status.** These are the *intended* invariants. The change
> implementing them is **in progress, not committed** — `_CloseTab` and
> the `kTVCloseTab` intercept exist in the working tree; the
> `Shutdown()` relocation of rule 3 and the backstop log line of rule 4
> are still to be folded in. Treat rule 3 as a statement of intent, not
> of current code.

**The principle, which is what makes the rules memorable rather than
arbitrary:** several pieces of genuinely *window-scoped* state — `zoom`,
`model`, `input_weight`, prompt history — are **stored on the front
tab**. So "destroy the tab, then ask the window to save itself" is
**inverted by construction**. Window-scoped state must be persisted
while the window is still whole.

The crash that proved it: closing the last tab ran
`ChatWindow::_SaveGuiPrefs()` from `QuitRequested()` after the card had
already been destroyed. `_Tab()` is `fTabView ? fTabView->FrontTab() :
nullptr`, `FrontTab()` derives from `BCardLayout::VisibleItem()`, and
that is null once the last card goes; `prefs.AddFloat("zoom",
_Tab()->ZoomFactor())` then dereferenced null. `DestroyTabAndView`
removes the card *first*, and only then does `OnTabRemoved` post
`B_QUIT_REQUESTED`. Pre-existing since `41a36f3` (tabs phase 3).

**The observed consequence was wider than the crash.** On the same path
`input_weight` was guarded but silently dropped, and
`SavePromptHistory` was guarded but skipped — so users were **losing
layout and prompt history even when it did not crash**. The null deref
was the loud symptom of a quiet data-loss bug.

The five rules:

1. **Window-scoped prefs are saved while the window is whole.**
   `_SaveGuiPrefs` and `SavePromptHistory` run *before* any tab is shut
   down or destroyed. Never hoist the `Shutdown()` loop above them in
   `QuitRequested`. (Doing so reintroduces the crash directly.)

2. **Closing the last tab quits the window with the tab still in
   place.** User-initiated closes go through `ClaudeTabView::_CloseTab`
   — `Cmd-W`, `CloseFrontTab`/`CloseTabAt`, and the tab's own close
   button via the `kTVCloseTab` intercept in `MessageReceived`. At one
   tab it posts `B_QUIT_REQUESTED` and leaves the tab alive, so
   **Cmd-W-at-one-tab and Cmd-Q are one path**, saving the same things
   in the same order. WebPositive is the precedent.

3. **`OnTabRemoved` means "removed from this strip", not
   "destroyed".** `GTabView::MoveTabs` (`GTabView.cpp:345`, reached
   from `TabsContainer::OnDropTab:242` — **tab drag-reorder, live
   today**) calls `OnTabRemoved` and then re-adds the same view.
   Session teardown therefore belongs at the destroy site (`_CloseTab`,
   immediately before `DestroyTabAndView`), **never in the removal
   hook**. With `Shutdown()` in `OnTabRemoved`, dragging a tab to
   reorder it silently cancels that tab's turn and destroys its sink
   while the view sails on looking healthy. `OnTabAdded` re-registers
   on the `MoveTabs` path, so the tab map stays consistent.

4. **The zero-tabs quit in `OnTabRemoved` is a backstop, not the normal
   path** — and it *is* reachable, via `MoveTabs`, so it is not dead
   code that can be reasoned away. `_SaveGuiPrefs` must tolerate a null
   front tab, **carrying previous values forward rather than writing
   defaults** (stale beats lost for a file rewritten wholesale). The
   backstop should **log when it fires**: it is the only signal that an
   unexpected removal path exists.

5. **Quit denies any pending permission prompt.**
   `ChatTabView::Shutdown()` is deny-then-join (§13.4a) and is safe
   from *any* caller; a worker parked in `fPermSem` must never be
   joined without being released first, or the join hangs forever.

6. **A helper window that hides instead of closing must be quit
   explicitly by its owner.** The settings dialog, and now the board
   (§14), both return `false` from `QuitRequested()` so that closing
   them hides them with their state intact. `BApplication` quits only
   when *every* window agrees to go, so such a window left alive
   **vetoes the shutdown the last `ChatWindow` just asked for** and the
   application never exits — no crash, no message, just a dead Cmd-Q.
   `ChatWindow::QuitRequested` therefore ends with a `Lock()`/`Quit()`
   for each helper it owns. The rule generalises: *if you make a window
   refuse to quit, name the owner that will overrule it.*

**We do not fix this by reordering `DestroyTabAndView`.** That is
vendored GTab code (§2.1); forking it further to serve one
application's pref-saving is the wrong trade. The fix belongs on our
side of the boundary.

**Locked-in behaviour worth stating rather than discovering:** quitting
with a tab awaiting a permission prompt **silently denies** it. That is
correct — quit is explicit user intent — but it is a decision, not an
accident.

Related: §9.2 (close = cancel + join before the view dies) and §13.4a
(deferred background prompts, `Awaiting` state, deny-then-join).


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
| 6 | Window = project, or hybrid inheritance? | **Window = project.** Side by side is two windows. Reverses the first §12 | §12.1 |
| 7 | Session browser: floating, or docked? | **Docked tree**, Genio-shaped; the gutter that floated it out was a styling defect | §12.4 |
| 8 | Where does a project default model live? | **`claude:default_model` on the root directory**; seeds the first tab, never overrides inheritance | §12.2, §12.3 |
| 9 | What is a role? | **An agent definition**, tools allow-list enforced | §13.1 |
| 10 | What is a person? | **A long-lived session in a role** — its transcript is its memory; no separate role memory | §13.2 |
| 11 | Delegation: sync or async? | **Sync `Ask` first**, guarded and permission-gated; the async board is next | §13.3, §13.4 |
| 12 | Faces at creation? | **Initials**; the pool stays in the picker | §13.2 |

Remaining unknowns are empirical rather than design choices — chiefly
whether cross-window drag (§7.2) behaves under a real async handoff, and
whether memory pressure (§9.3) ever justifies a cap.

Decision 4 has since narrowed: `Cmd-N` still spawns a window, but under
decision 6 it should open with *no* project and prompt (§12.5). §6.2's
"keep the model `BMenuField` inside the dialog" did not survive either:
the per-session picker is a top-level **Model** menu, the token bar
shows the current model, and the dialog holds the *project default*.
Decisions 1–5 otherwise stand.


## 12. Projects — a window is a project

Rewritten after phases 1–3 shipped and the design was used in anger.
The first version of this section chose *hybrid inheritance* (a new
tab inherits the current tab's project; any tab can be re-pointed) and
rejected *window = project* because it "forbids two projects side by
side in one window". That objection turned out to rest on an
assumption: that side by side meant *one* window. Two tiled windows
are side by side too, and Haiku makes that trivial. Once that is
allowed, the simpler model wins on every other axis.

### 12.1 The rule: one window, one project

A `ChatWindow` **is** a project. Every tab in it belongs to that
project. A new window is a new project. The title bar reads
`Claude: <project leaf>`.

Considered and now rejected:

- **Hybrid inheritance** (the previous choice). Gave the window-as-
  project *feel* by default without enforcing it. In practice the
  enforcement is the feature: it is what lets the title, the sidebar,
  the session filter and the team all be per-window without ever
  asking "which project is this tab on?".
- **Every tab independently chosen.** Maximum flexibility, laborious
  for the common case.

What this deletes: all of the old §12.4 — project name in tab labels
when a window is mixed, the deterministic accent hue per project, the
colour-vision constraints around it. None of it has a purpose once a
window cannot be mixed. (The accent-colour channel has since been
reused for something that *is* per-tab: the person's face, §13.)

The one back door to keep shut: a tab's own working directory
(`session_dir`, tier 1 of `ResolveWorkingDir`) must stay — launch-scoped
`-w`, Genio's `--project-dir`, and restored `.session` files depend on
it — but it must not be *user-settable per tab* in a way that reopens
mixed windows. Today it is hidden in Settings ▸ This session, which is
the right amount of hidden.

### 12.2 What a project is

A **root directory**, from which everything else follows:

- `CLAUDE.md` at the root is the project memory (§4.1, done).
- `.claude/agents/*.md` at the root is the project's team (§13).
- `claude:default_model`, a BFS attribute **on the root directory**, is
  the default model for new conversations in the project. Tier 2 of
  `config::ResolveModel`. Stored on the directory rather than in prefs
  so it follows the directory, needs no prefs migration, and stays out
  of the repository — a model preference is the user's, not the
  project's.
- Sessions carry `claude:project` (indexed) = the root path. The
  sidebar filters on it. Sessions from before the attribute existed
  have none and show in every window until first saved under one — a
  self-migrating scheme that needed no one-off step.

Set via **File ▸ Project Directory…** (which relabels itself with the
leaf) and, for the default model, **Settings ▸ This project**.

### 12.3 Precedence, in exactly one place each

Two functions, same discipline, same reason: resolving these in two
places is how the model gets told one thing while the tools do another.

`config::ResolveWorkingDir(session_dir, project_dir)`: session's own,
else project, else empty (→ process cwd, what the CLI wants).

`config::ResolveModel(role_model, project_default, config_model,
last_used)`: role's `model:`, else project default, else a config model
that differs from `kDefaultModel` (a pin), else last used, else
default. A session restored from a `.session` file does not come
through here at all — its stored model wins outright.

**Seed, don't override.** `ResolveModel` decides where a window's
*first* conversation starts and where a role-less new tab lands. A tab
opened beside another inherits that tab's model. Switching one tab to a
different model and opening another keeps the inheritance; it is the
behaviour people notice and like.

### 12.4 The sidebar: a project tree

The session browser is a `ProjectTreeView` (`BOutlineListView`) docked
left in a `BSplitView`, in the shape of Genio's project tree. It
replaced the floating `SessionWindow`, which had replaced a docked
sidebar because of "a leftover splitter gutter and grey strip" — a
styling defect, not an argument. Collapsing the split item and zeroing
the splitter while collapsed leaves no gutter.

```
▾ haiku-claude-cli               ← the project
  ▾ Team                         ← §13
    ▾ ▌Developer                 ← role; stripe = its colour
        ◉ Anna Lindqvist · tab strip fix (14)   ← person; bold = open
  ▾ Unassigned                   ← sessions with no role, by date
    ▾ Today
    ▸ Earlier
  ▸ Files                        ← planned; the root exists for it
```

Rules: double-click a conversation opens it in a tab — an existing tab
comes forward, a pristine front tab is reused, otherwise a new tab; it
never overwrites the front conversation. Double-click a role adds a
person. Headings toggle on click and are never selected. Bold marks
sessions open in a tab; the selection follows the front tab only when
the front actually changes, so it cannot stomp a multi-selection built
for Delete. Cmd-B collapses. Width and visibility persist.

Outline levels leave level 1 free beside Team for **Files**: the
project directory, lazily expanded, double-click opening in Genio via
the existing round-trip, drag-to-input inserting a path. Not built.

### 12.5 Open questions

- ~~**Prefs are still one window.**~~ **DONE.** `gui_prefs.msg` now holds
  a `window` array of records, one per window, each carrying the keys
  that used to sit at the top level. A legacy flat file is still read as
  a single record and rewritten in the new shape on the next save.

  Two things this forced that the entry did not anticipate. First, the
  file describes the whole layout, so no window can write it alone —
  saving walks the application's windows and writes them all
  (`ChatWindow::SaveAllWindowPrefs`). Second, that walk has to read other
  windows' state, and taking one window's lock from another window's
  thread is how BeAPI deadlocks are made; it uses `LockWithTimeout` and
  falls back to that window's last cached record, because losing the race
  should cost a slightly stale frame, never a window vanishing from the
  layout.

  Quit ordering needed a flag: on application quit every window is
  closing, and each one's `QuitRequested` omitting itself would leave the
  file listing nothing. The app writes the full layout once up front and
  sets `SetAppQuitting`, after which the windows leave the file alone.
  Closing *one* window of several still drops just that one.
- ~~**`File ▸ New Session` spawns a window on the same project.**~~
  **DONE.** It is now *New Window*: an empty window that then asks which
  project it is for, opened with no preferences record so it does not
  inherit the last layout's tabs. *Open Project…* and *Open Recent* ship
  with it; both open the project in a window of its own, and an
  already-open window on that project is brought forward instead of
  duplicated — a window is a project, so two windows on one project are
  two views of the same thing.

  The recent list lives at the top level of `gui_prefs.msg`, which is
  free now that per-window state moved into records. That needed
  `CarryForwardAppKeys`: the file is rewritten wholesale on every save,
  so without it opening a second window would silently wipe the list.
- ~~**Cross-window drag (§7.2)**~~ **DONE as an explicit command.**
  Moving a conversation to another project re-points its working
  directory and project, hands it that window's role registry, and saves
  — so the next save re-files it, exactly as decided. The drag *gesture*
  is still not built; see the note at the top of §7.2.
- **Split panes within a project window** (Genio-style) — additive,
  later.


## 13. Team — roles, people, delegation

Added after §12. The tree started as "the project's conversations
grouped by date" and became a team, because that is a better mental
model for what the conversations are *for*.

### 13.1 A role is an agent

A role is the **job**: architect, developer, QA. It is exactly an agent
definition (`agents.h`) — the Claude Code subagent file format, so
nothing new was invented and every role is also reachable through the
`Task` tool. Loaded from the user library (`<ConfigDir>/agents`) and
the project (`<root>/.claude/agents`, now resolved from the window's
root, not the cwd — the same defect §4.1 found for `CLAUDE.md`).

Fields, all in frontmatter: `name` (the id and filename), `title` (the
job, shown in the tree), `description`, `model`, `color`, `tools`; the
body is the persona. `title` is the one addition to the format; the CLI
ignores it. `agents` gained `Save`/`Delete` for the Role dialog; it was
read-only.

**The tools allow-list is enforced**, and this is what makes a role a
role rather than a request: `tools::Context::allowedTools` is set per
turn from the role, `Definitions()` omits everything else so the model
is never offered a tool it cannot have, and `Run()` refuses a call for
one if it arrives anyway. A QA person cannot `Edit` by construction.
(It was not enforced before — not even for subagents.)

### 13.2 A person is a long-lived conversation

A person is a **session held in a role**, with a name and a face. Their
memory is their transcript: "talk to Anna again" is reopening her. Many
people per role is many parallel long-lived conversations. This
dissolved the role-memory question (`ROLE.md` and friends) that the
first design was heading for — a person *is* the memory.

- Created by double-clicking a role: a tab, a generated name (`namegen`,
  plain data tables), saved at once so the person exists in the tree
  and survives relaunch *before* their first turn. That last point
  produced a real bug: `LoadSession` rejected an empty transcript as
  unreadable, so opening a person before their first turn silently did
  nothing and their first turn saved to a new, nameless file.
- `claude:role` and `claude:person`, indexed attributes plus envelope
  fields. Unlike `claude:project`, an empty role/person is *written*
  (attribute removed), so unassigning takes effect on the next save.
- The role's prompt is applied at request time, prepended to the
  session's own system prompt (the shape `api.cpp` uses for subagents),
  behind an identity line — *Your name is Anna Lindqvist. You are the
  Developer on this project's team. Answer as yourself.* Editing the
  role file reaches every person in it on their next turn. A role whose
  file has gone degrades to the plain prompt.
- Labelled as themselves everywhere: tab label, tab face, tree row
  (`name · topic (turns)`), transcript reply label.

**Faces.** Initials on a disc in the role colour by default, nothing
stored. *Choose picture…* offers a pool of procedurally drawn faces (48,
features hashed from the index, rendered at 4× and scaled) plus images
in `<ConfigDir>/avatars`, or a file. Stored as a `claude:avatar`
attribute (`pool:N` / `file:path`, what the tree renders from, crisp at
any size) and as the session file's own icon (`BNodeInfo`, so Tracker
shows the face). The pool was tried as the creation default and set
aside — initials for now.

### 13.3 Delegation: `Ask`

One person can put a request to another. The target runs a turn **in
their own session** — their persona, model, sandbox, allow-list — and
the reply comes back as the tool's result. This is what makes the team
a team: `Task` could spawn an anonymous colleague of a role; `Ask`
reaches Anna, who remembers.

Mechanism: the core knows a seam, `tools::SetTeamHooks(roster, ask)`;
only the GUI installs it, so the CLI never offers `Ask`. The handler
runs `ChatSession::RunDelegatedTurn` **on the asker's worker thread**.
A `DelegateSink` passes permission prompts, choices and tool status to
the target's tab (the user answers *for* the colleague and sees what
they do) but not the text stream — the finished exchange is rendered
afterwards via `MSG_REMOTE_APPEND`, marked 🤝 with the asker's name.
`MSG_REMOTE_APPEND` is handled by the *tab* now, so it lands in the
target's tab rather than the front one (this also corrected the
Telegram path).

Guards: a busy target refuses (own turn or another delegation —
`IsBusy()` covers both, so the user cannot start a turn on top); no
asking yourself; depth ≤ 3; cycle detection along a thread-local chain.
`Ask` is not read-only, so it goes through the permission prompt, whose
preview shows who and what before a colleague spends tokens. The
asker's cancel flag stays installed: Stop in the asker's tab stops the
colleague too.

**The roster is everyone in the tree for the asker's project**, not
only open tabs — on-disk people are found via the session store, and a
colleague who is not live is opened on demand (tab created *behind* the
current one) and waited for. The first version used live sessions only,
and a lead planned against whoever happened to be open.

A lead is just a role: persona *plan, delegate with Ask, integrate,
report*, `tools: Ask, Read, Grep, Glob, TodoWrite, TodoRead` so it
cannot implement by construction, and told to plan from the roster in
the tool description rather than a fixed org chart.

### 13.4 Hazards and what is next

- **Permission prompts in background tabs (§9.1).** See **§13.4a**,
  which supersedes this entry. The original wording — "reads as a
  hang", "small" — is believed wrong on both halves: source reading
  says the window's message loop *stalls* rather than the turn merely
  looking stuck, and the fix carries a deferral mechanism plus two
  latent semaphore bugs with it. Medium, not small.
- **The agent registry is per-project (was phase 2.5b). DONE.** It used to
  be a process-wide vector, so two project windows with different
  `.claude/agents/` each saw whichever loaded last. Worse than the
  documented symptom: `Find()` hands out raw pointers *into* that vector,
  and one window refreshing its tree could `clear()` and reallocate it
  under another window's in-flight turn — a data race with use-after-free
  potential, not just the wrong roles.

  Now an immutable `agents::Registry` snapshot per project root, handed
  out as `shared_ptr<const Registry>`, so a pointer stays valid as long as
  its holder keeps the `RegistryPtr`. A `ChatWindow` owns its project's
  snapshot; each `ChatSession` carries it and installs it on the worker
  thread for the length of a turn via `agents::ScopedRegistry`, which is
  how `api.cpp` (subagent_type) and `config.cpp` (`SystemBlock()`) resolve
  correctly with no signature changes. The CLI sets a process default once
  and is otherwise untouched.

  Note for anyone extending this: there is deliberately no "install on
  this thread for good" call. A `BWindow`'s constructor runs on the thread
  that *created* the window, not on its looper thread, so such a call
  would reliably install onto the wrong one.
- **The board** — level-2 orchestration. What synchronous `Ask` cannot
  do: work that outlives a turn, runs in parallel, or waits for the
  user. Tasks as files under `<root>/.claude/board/` with
  `claude:assignee` / `claude:status` / `claude:from` attributes (a
  board is project state, so it lives in the repo, unlike a face);
  shown as a kanban window by status (§14 — it began as a tree branch
  and moved out); `Assign` as the non-blocking
  sibling of `Ask`; a task runs as a delegated turn when the user
  presses **Run** (user-gated by default; a per-person *autonomous*
  switch later); the result becomes the task's Done note and is told
  to the requester on their next turn rather than blocking them.
- **The skills registry is process-wide, and project skills are
  cwd-relative.** `skills::Load()` replaces a single global vector and
  `paths::ProjectSkillsDir()` resolves against the process working
  directory, not the window's project. Same shape as the agent-registry
  bug fixed in 2f6d21e, with the same two consequences: two project
  windows share one skill set, and whichever refreshed last wins.

  It has not bitten yet because every window scanned the same cwd, so
  the result was at least consistent. It matters more now that skills are
  created automatically into a project and that a role's skills are meant
  to be that project's. The fix is the one that worked for agents —
  immutable per-project snapshots behind a shared_ptr, with a scoped
  install for the worker thread — plus a `ProjectSkillsDir(root)`
  overload to match `ProjectAgentsDir(root)`.

- Cost visibility per delegated turn in the asker's transcript.
- A meeting tab (one message, every person in a role answers). Later.

### 13.4a Background permission prompts: "waiting on you"

Supersedes the first bullet of §13.4. **Change 1 is implemented**; Change 2
(inline in-tab prompt, click-badge-to-select, animation) is still design
only. See "Scope" for why this was two changes, not one.

The deny-then-join contract established here is relied on by the tab and
window lifecycle rules in **§9.7** (rule 5): `Shutdown()` is safe from any
caller, which is what lets the last-tab close and `Cmd-Q` share one quit
path.

#### The re-diagnosis

> ✅ **Confirmed by source reading.** The claim below was verified against
> the tree: `ChatTabView` is a `BView` (`chat_tab_view.h`), so
> `_HandlePermRequest` runs on the window thread and ends in `alert->Go()`,
> and `BAlert::Go()` on a window thread pumps `UpdateIfNeeded()` in a
> timed loop without dispatching messages. Both "live bugs" below were
> also confirmed and are now fixed, with regression tests in
> `tests/unit/gui_sink_test.cpp`. Bench confirmation of the *user-visible*
> symptom (front tab stops streaming) is still worth doing, but the
> mechanism is no longer in doubt.

§13.4 says a blocked background prompt "reads as a hang". We now
believe it is worse than that, and differently shaped:

- `ChatTabView` is a `BView` (`chat_tab_view.h:58`), so
  `_HandlePermRequest` (`chat_tab_view.cpp:1525`) runs **on the window
  thread**, and ends in `alert->Go()` (`:1560`).
- `BAlert::Go()` on a window thread pumps `UpdateIfNeeded()` but
  dispatches no messages.

So a background-tab prompt does not hang silently — it stalls **the
entire window's message loop**. The front tab stops streaming, the tab
strip stops responding, and you cannot switch tabs to get the context
you need in order to answer. Worse, the alert that appears identifies
only the tool (`Allow tool: Bash` plus preview): **it does not say
which tab or which person it belongs to**, so the modal you are
looking at is unanswerable without the context the modal is blocking
you from reaching.

The consequence that drives the design: **a tab flash cannot be built
on top of this.** The thread that would draw the flash is the thread
that is blocked. Any marker posted as a message is not dispatched
until the alert is answered — precisely when the marker is no longer
needed. Making background prompts non-blocking is therefore a
*prerequisite*, not a refinement. The marker is the easy half.

#### State model: two orthogonal axes

Do **not** overload `IsBusy()`.

- **Lifecycle** — `IsBusy()` (`chat_session.h:189`), untouched. While a
  prompt is outstanding the worker is parked in `sem_wait`
  (`gui_sink.cpp:94`/`:113`), so `fWorkerRunning` is *still true*. The
  guards at `chat_tab_view.cpp:1338`, `:1376`, `:1420` and
  `chat_window_sessions.cpp:525` go on refusing a second turn with
  **zero edits**. A tab waiting on a prompt genuinely *is* still busy
  for their purposes.
- **Attention** — new, on `ChatSession`:

```cpp
enum class Awaiting { kNone, kPermission, kChoice };
std::atomic<Awaiting> fAwaiting { Awaiting::kNone };
Awaiting AwaitingInput() const { return fAwaiting.load(); }
```

"Waiting on you" is a **sub-state of busy, not a sibling**. That is
the framing that makes the change regression-free.

Enum rather than bool because **`AskChoice` shares `fPermSem` with
`AskPermission`** (declared `gui_sink.h:93`, noted in the comment at
`:96`; `AskChoice` at `gui_sink.cpp:78`, `AskPermission` at `:98`) and
has the identical defect via `_HandleChoiceRequest`
(`chat_tab_view.cpp:1576`) → `modal->Go()` (`:1607`). **Cover both
doors or the bug simply moves.**

#### Signalling path

No new cross-thread machinery and **no new message code** — the
hand-off already exists end to end:

1. Worker thread → `GuiSink::AskPermission` posts `MSG_ASK_PERM` to
   `BMessenger(tabView)`. *(existing)*
2. Target tab's **window thread** → `_HandlePermRequest`. **New:**
   stash the pending request on the session, set `fAwaiting`, then
   branch — front tab presents it now; **background tab returns
   without calling `Go()`** and posts `MSG_TAB_STATE`. The worker
   stays parked; nothing else blocks.
3. `ChatWindow` `MSG_TAB_STATE` (`chat_window.cpp:1656`) →
   `ClaudeTabView::RefreshTabLabels()` (`:470`), which *already* walks
   every tab, reads its `ChatSession` and pushes label + avatar into
   `ClaudeTab`. Add `ct->SetAttention(...)` beside the existing
   `SetAvatar(...)` (`:496`).
4. The same trigger invalidates the tree row.

Step 3 is already "read session state, push to tab" — the marker fits
its existing shape exactly.

#### Surfaces: both

- **Tab badge — required.** Draw in `ClaudeTab::DrawContents`
  (`chat_window.cpp:267`), which already composes face + label + close
  button and already reserves width via `MaxSize()` / `_AvatarWidth()`
  (`:261`, `:249`). One more element in that composition — **no new
  widget**, so the vendored `GTab` / `GTabView` / `TabsContainer`
  family (§2.1) carries it unmodified.
- **Tree badge — also required**, in `SessionTreeItem::DrawItem`
  (`project_tree.h:70`), which already custom-draws. The tree is the
  only **complete** surface: the waiting tab may be scrolled out of
  the strip, live in a different window, or not be open at all.
- **Static badge, not a flash.** The state persists until answered, so
  the indicator must too. A flash is a transient the user can miss and
  needs a timer (`MSG_TICK` belongs to the spinner). Get the steady
  state right; animate later only if it still feels needed.
- **Click-to-select** is the intended gesture — it collapses "notice"
  and "act" into one.
- **No window-title and no Deskbar signalling.** The title derives
  from the front tab.

#### Clearing

Single writer, one place: **where the reply is delivered.** Set
`kNone` and post `MSG_TAB_STATE` immediately adjacent to
`DeliverPermissionReply()` / `DeliverChoiceReply()` (`gui_sink.h:84`,
`:89`; call sites `chat_tab_view.cpp:1568`, `:1571`, `:1587`,
`:1610`). Impossible to leak.

Deferring the prompt **dissolves** the "answer in the background tab
versus be taken there" question: you must be at the tab to answer,
because that is where it renders. `OnTabSelected` presents any pending
request. That is the simplification that makes clearing trivial.

#### Edge cases — two are live bugs today

- **Stop while waiting (live bug).** `ChatSession::Cancel()`
  (`chat_session.h:200`) sets `fCancel` only — verified: it never
  posts `fPermSem`. The worker is parked in the semaphore, not in the
  API call, so Stop does nothing and reads as dead. Stop must deliver
  a **deny** to release it.
- **Tab close / window quit while waiting (live bug).**
  `ChatSession::Join()` (`chat_session.h:204`, also called
  defensively from `~ChatSession`) joins a worker that is parked
  forever. Must **deny-then-join**, or close/quit hangs.
- **Ludicrous mode toggled mid-wait.** Do not retroactively
  auto-answer an already-pending prompt; the mode is checked on entry
  (`gui_sink.cpp:102`, `:202`). Leave it alone.

#### Scope: medium, not small

§13.4 called this small. It is **medium** — but *not* for the reasons
the surrounding hazards suggest:

- **§4 de-globalisation is not blocking.** Attention is per-
  `ChatSession` from day one; it was never global state.
- **The process-wide agent registry (§13.4, phase 2.5b) is not
  blocking.** Attention is about a *session*, not a role. Do not build
  a process-wide attention registry for this.

The real cost is the deferral mechanism — a parking spot for the
pending request, a presentation path for a deferred prompt — plus the
cancel/close fixes.

#### Two changes

- **Change 1 — the fix. DONE.** Defer background prompts; attention state
  on `ChatSession`; badge in tab and tree; release-on-cancel and
  release-on-close. The **front-tab path is completely unchanged**, and
  a deferred prompt is presented as today's `BAlert` when you select
  the tab. Self-contained, touches no prompt UI, and is most of the
  value.

  One hazard found while building it that is *not* in the design above:
  `Deliver*Reply()` and `ReleasePending()` must claim the prompt (the
  atomic exchange) **before** writing the result, not after. Writing
  first lets a call that loses the race overwrite the winner's answer —
  a close arriving just after an *Allow* turned it into a *Deny*. Caught
  by `gui_sink_test.cpp`, "a reply racing a release".

- **Change 2 — the polish.** Inline in-tab prompt replacing the alert;
  click-badge-to-select; optional animation. **Not built.**

If only one ships it must be **Change 1** — and Change 1 is worth
doing **even if the badge were dropped entirely**, because it is where
the two latent semaphore bugs get fixed.

### 13.5 Test cases worth writing down (adds to §10)

- T1 A person with zero turns can be opened from the tree and restored
  on launch, and their first turn saves to *their* file.
- T2 A role with `tools: Read` cannot `Edit`; the tool is absent from
  the request and refused if called.
- T3 `Ask` to a colleague whose tab is closed opens the tab behind the
  current one and completes.
- T4 `Ask` refuses: self, depth 4, a cycle, a busy target.
- T5 The 🤝 exchange lands in the target's tab when it is not in front.
- T6 Deleting a role moves its people to Unassigned with name, face and
  transcript intact.


## 14. The board as a kanban window

The board is a window of its own: four columns — To do, In progress,
Done, Blocked — with tasks as cards you drag between them. It began as
a branch of the project tree (§12.4); that branch has since been
removed, so the window is now the only place tasks are shown.

### 14.1 Why a window and not a tab

**In this GUI a tab *is* a conversation.** `ChatWindow::_Session()`
resolves through the front tab and is read in some 55 places. A tab
holding something that is not a conversation would turn every one of
those into a null case — the same inversion §9.7 describes for
window-scoped prefs, arriving from a different direction. The saved
session browser set the precedent in 1.15.0 by moving out of the
sidebar into a window; the board follows it.

The sidebar was also simply the wrong shape. A kanban wants width, and
the tree is a column.

### 14.2 The window owns no policy

Running a task, marking it done, reassigning and deleting are all
things `ChatWindow` already does. Every action on the board is posted
to it as **the same message the tree used to send**, so there is one
implementation of each and the window holds no policy of its own.

Those handlers originally read `fTree->SelectedTasks()` directly. They
now take the task paths **from the message**: `_TaskPathsFrom()` reads
`"path"` and infers nothing from any selection elsewhere. While both
surfaces existed this kept them from reaching into each other; now that
the tree branch is gone it is what stops an action with no path from
guessing at one.

**The tree no longer lists tasks** (removed after the window landed —
two views of the same thing, one of them cramped). Two consequences
worth stating, because neither is visible in the diff that removes the
branch:

- `_NewTaskFor()` used to be made visible by the tree refresh that
  followed it. With no branch to appear in, posting a task from
  **Assign task…** would look like nothing happened, so it now shows
  the board.
- The board directory is still watched by the node monitor (§12.4), and
  `_FeedBoardWindow()` still hangs off `_RefreshSessionList()`. The
  refresh path outlived the branch that motivated it.

Right-clicking a card opens **Run / Mark done / Reopen / Delete** — the
menu the tree used to carry. It intercepts **only the secondary
button**: `BListView` starts the drag from inside its own `MouseDown`
tracking loop, so an override that swallowed a primary click would stop
cards being dragged between columns. Every other button falls straight
through to the base class.

`ChatWindow` refuses all of Run, Mark done and Delete for a task with a
turn in flight, so the menu disables them rather than offering an action
that would quietly do nothing. The menu is asynchronous and therefore
sets `SetAsyncAutoDestruct(true)`; without it every right-click leaks a
`BPopUpMenu`.

Status is the only thing a drag writes, via `MSG_TASK_SET_STATUS`. A
task with a turn in flight is **not the user's to move** — its status
is about to be written by the run that owns it — so `ChatWindow` drops
the message for any path in `fRunningTasks`.

### 14.3 Three traps worth naming

All three were live in the first draft and none announces itself.

- **`"source"` is not the view.** `BInvoker::Invoke` adds a `"source"`
  pointer, and it is tempting to compare it against the list that sent
  a selection message. `BListView` inherits `BView` *and* `BInvoker`,
  so that pointer is the `BInvoker` subobject at a non-zero offset and
  **never compares equal** to the `BListView*` you are holding. The
  effect is not a crash: every column gets deselected, including the
  one just clicked, and selection appears not to work at all. The
  columns now carry their own index in the message.

- **Clearing a selection sends a selection message.** `DeselectAll()`
  invokes, asynchronously. So "select here, clear the others" has the
  cleared columns answering back, and the echo arrives *after* the
  handler that caused it — clearing the card the user just picked.
  The guard is that **only a column that still has a selection clears
  the others**; an echo arrives with none and stops there. A re-entrancy
  flag does not work here, because the echo is queued rather than
  delivered inside the call.

- **A `BStringView` caps the width of everything above it.** Its
  `MaxSize()` is its *preferred* width — measured, 74px for "To do" —
  not `B_SIZE_UNLIMITED`. A vertical group is no wider than its most
  constrained child, so each column was capped at the width of its own
  label, the strip at the sum of the four, and
  `B_AUTO_UPDATE_SIZE_LIMITS` handed that straight to the window.
  Measured: **min and max width both came out at 375px** — equal, so
  the board opened narrow *and could not be resized at all*, and the
  900px frame it was given was silently clamped. With
  `SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET))` on the
  headers: min 507, max unlimited, frame honoured.

  The general rule: **a label in a layout is a width constraint unless
  you say otherwise.** When a window will not resize, measure the
  window's own size limits first — if min equals max, the cause is a
  child's maximum, and the culprit is usually the most innocent view
  present.

### 14.4 Two names for a status, and a markdown detail pane

A status has a **stored** name and a **displayed** one, and they are not
the same function. `board::StatusName()` produces `todo` / `doing` /
`done` / `blocked` — that string goes into a BFS attribute and is parsed
back by `ParseStatus()`, so changing it would orphan every task already
on disk. `board::StatusLabel()` produces "To do" / "In progress" /
"Done" / "Blocked" and is free to be reworded at will. Both the kanban
headers and the sidebar tree read the label from that one function, so
renaming a column is a one-line change and the two surfaces cannot
drift apart.

The detail pane renders the request as **markdown**, through the same
`md::MdRenderer` the transcript uses. Two things this needed:

- `MdRenderer` never sees fenced code blocks in a chat tab — ChatWindow
  strips them first — so the board unwraps ``` fences itself and emits
  their contents as monospace runs. Without that a task containing code
  would display its fences literally.
- The renderer emits `kColorText`, a light grey chosen for the
  transcript's dark background. A default `BTextView` is white, so the
  pane takes `kColorChatBg` too; otherwise the text is grey on white and
  effectively invisible. A styled pane must also be `SetStylable(true)`
  or every run's font and colour is silently dropped.

The task's `title` **is** the first line of its request (`TitleOf()`,
capped at 80 chars), so printing a title line above the body said the
same thing twice. The first line is promoted to an `#` heading instead,
unless the body already opens with a heading of its own.

### 14.5 Staying in step

`_FeedBoardWindow()` is called from `_RefreshSessionList()` — the same
place the tree is rebuilt — so the two cannot disagree, and the node
monitor (§12.4) drives both. A refresh preserves the selected card by
path. When that card is *gone* the detail pane must be reset rather
than left stale: it is what disables **Run**, and a stale pane leaves
the button pointing at a task that no longer exists.

Lifecycle is §9.7 rule 6: the board hides rather than closes, and
`ChatWindow::QuitRequested` quits it explicitly.

### 14.6 Test cases worth writing down (adds to §10)

- B1 Dragging a card to another column moves it, and the tree shows the
  same move.
- B2 Dragging a card onto the column it already occupies writes nothing
  — no node-monitor churn.
- B3 A running task refuses to be dragged, marked done, or deleted.
- B4 Selecting a card in one column clears the selection in the others,
  and the card stays selected.
- B5 A refresh keeps the selected card; deleting it resets the detail
  pane and disables Run.
- B6 Double-clicking a Done card does not run it.
- B6a Right-click offers Run/Mark done/Delete, disabled while the task
  is running, and Reopen instead of Run on a Done card. Dragging still
  works after the menu has been used.
- B7 Cmd-Q with the board open quits the application. With the board
  open *and* hidden, likewise.
- B8 The board opens at its intended size and can be resized wider and
  narrower. (Regression guard: the window's min and max width must not
  be equal.)
