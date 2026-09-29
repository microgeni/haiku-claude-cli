# Smart reloading: developing against a live GUI

Design note, architect (Signe Löfgren), for Filip Blom.
Status: design written 2026-09-29 05:54. Items 1–10 of §6 are now done; 11 is moot (see below)
(see the "Progress" note under §6); the rest is still design only.
Verified against `dev` at the time of writing; line references are
indicative, not load-bearing.

## 0. Summary, and the two things that change the shape

Two findings up front, because they redraw the problem.

**(a) Tier-A hot reload is already built for roles, and it already works.**
`ChatWindow::_RefreshSessionList()` (`chat_window_sessions.cpp:584`) calls
`agents::Load(...)` and then pushes the fresh snapshot onto every open tab
via `tab->Session()->SetAgents(fAgents)`. `_RearmWatches()`
(`chat_window_sessions.cpp:1148`) already watches `UserAgentsDir` and
`ProjectAgentsDir` *per file* (`B_WATCH_STAT | B_WATCH_ATTR`), which is
what catches a prompt rewritten in place. `B_NODE_MONITOR` →
`_ScheduleTreeRefresh()` → debounce → `MSG_TREE_REFRESH` →
`_RefreshSessionList()`. So editing a role's Markdown in an external editor
*already* takes effect in open conversations with no restart. The work
remaining in tier A is not to build this path but to **extend it to the
registries that were left out**.

**(b) The registry that was left out is `skills`, and reloading it is
currently a data race.** `agents` was de-globalised into an immutable
`Registry` + `shared_ptr` snapshot precisely because `Find()` hands out
raw pointers into a vector that another thread could reallocate
(`agents.h:88-101`, which says so). **`skills` never got that treatment**:
it is still `void Load(...)` replacing a process-wide vector, with
`const std::vector<Skill>& All()` handing out a reference into it
(`skills.h:62,65`). And `chat_session.cpp:1198` calls `skills::Load()`
**from a worker thread mid-turn** after `WriteSkill`. Today that is a
latent race — two sessions, one writing a skill while the other composes a
system prompt. Wiring skills into a filesystem watcher would take that from
"latent" to "routine", because reloads would then fire on someone else's
editor save rather than only on an explicit tool call.

So: skills must be snapshotted *before* it is hot-reloaded, not after.

Everything else below is smaller than either of these.

## 1. Tiers of change

**Tier 0 — read per use.** Things already re-read from disk each time they
are needed: session files, `CLAUDE.md` project memory, board task
attributes. Nothing to design; these are never stale.

**Tier 1 — cached in a registry, hot-reloadable.** `agents/*.md`,
`skills/*.md`, syntax styles and language grammars, `gui_prefs`. These are
parsed into in-memory structures held across turns. Hot-reloadable in
process, given (i) a snapshot discipline so readers are not invalidated,
and (ii) a turn-boundary rule (§2). Roles: done. Skills: needs §0(b) first.
Styles: see below.

**Tier 2 — C++ code. Not hot-swappable. Say so plainly.** There is no
`dlopen` plugin boundary in this codebase, no stable ABI between the GUI
shell and anything else, and inventing one is out of scope and would be the
wrong trade — it would mean designing an interface for every seam we
currently cross with a direct call, forever, to save a ten-second relaunch.
The honest answer for tier 2 is §3: make restart cheap and lossless.

**Tier 1½, worth naming because it looks like tier 1 and behaves like tier
2:** the `.rdef` — app signature, version, `B_SINGLE_LAUNCH`, icon. It is
data, but it is merged into the binary by `rc`/`xres` at link time
(`Makefile:360-378`), so changing it requires a rebuild *and* a relaunch.
Do not let anyone plan to reload it.

Styles are a near-miss for tier 1: `code_styler::FindDefaultTheme()`
already has a three-step search ending in a development fallback relative
to the binary (`code_styler.cpp:364-372`), so a dev build finds
`assets/data/styles` with no install. What it lacks is re-reading after the
file changes. That is a genuine but low-value reload — you are not editing
`dark.yaml` on most iterations — so it goes last.

## 2. The data hot-reload path

**Where it lands: `ChatWindow`, not `BApplication`.** This is already
decided by the architecture and should not be revisited. A window *is* a
project (`TABS_PLAN.md` §12.1); its roles are the user library merged with
*its own* `.claude/agents`. Two windows on two projects legitimately
resolve the same role name differently. Putting the reload on
`BApplication` would reintroduce exactly the process-wide-vector bug that
`agents::Registry` was created to remove. The one thing that belongs at app
level is `agents::SetProcessDefault()`, which is a fallback for threads
that never install a snapshot (the CLI's world) — leave it as is.

**Per-session snapshot, not a global.** Also already the design:
`ChatSession` holds a `RegistryPtr`, and its worker installs it for the
turn with `agents::ScopedRegistry` (`chat_session.cpp:401,447,873,919`).
That is what makes a mid-turn reload safe in principle — the worker holds
its own reference-counted snapshot, so replacing the window's snapshot
cannot pull the prompt out from under a running turn. A turn that began
under role revision *N* completes under revision *N*; revision *N+1*
applies to the next turn. That is the correct semantics and it needs no
change.

⚠️ **But the hand-off itself is not thread-safe, and this is a real bug to
fix while you are here.** `SetAgents()` is called from the window thread
while the worker may be calling `Agents()` to copy the pointer. Copying a
`shared_ptr` is not atomic with respect to assigning it; `std::atomic<
std::shared_ptr<T>>` is C++20 and this is C++17. Pick one:

- guard `fAgents` with a small mutex (simplest, uncontended, correct); or
- defer the push: if `IsBusy()`, stamp the session "registry pending" and
  swap at turn end.

The mutex is the better trade — it is three lines and it does not introduce
a second state machine. The deferred variant sounds tidier but means a long
turn silently runs old roles with no indication why.

**Debounce.** Already correct and already documented in `gui_messages.h:154`
— one save produces a burst of node-monitor messages, so the handler
schedules `MSG_TREE_REFRESH` on a runner rather than rebuilding per
message, and drops the runner before rebuilding so the next burst can
re-arm. Reuse it verbatim for skills; do not add a second timer.

**What must NOT be reloaded mid-turn.** With snapshots, "must not" reduces
to one rule: *nothing already captured for the running turn may be mutated
in place.* Concretely — the system prompt, the role's tool allow-list, and
the model are resolved at turn start and must stay fixed until it ends.
Snapshots give you this for free; a global vector does not, which is the
whole of §0(b). The visible symptom of getting it wrong is not a crash but
worse: a turn whose second half obeys different instructions than its
first, which is near-impossible to diagnose from a transcript.

**The concrete extension**, then, is small: give `skills` a `Registry` +
`RegistryPtr` mirroring `agents`; add `UserSkillsDir()` and
`ProjectSkillsDir(root)` to the `withFiles` list in `_RearmWatches()`; call
`skills::Load()` beside `agents::Load()` in `_RefreshSessionList()`; and
change `chat_session.cpp:1198`'s mid-turn reload to publish a new snapshot
rather than mutate the global.

## 3. Fast restart for code changes

Restart is already most of the way to lossless, which is the good news.
`chat_window_prefs.cpp` saves, per window (`guiprefs` window records —
`gui_prefs.h` documents the multi-window array), the frame, `project_dir`,
the `open_tab` list of session paths, the model, `sidebar_shown` and
`always_show_tabs`; and it carries forward app-level keys so a save does
not discard them. Conversation *content* is not at risk at all — it lives
in `.session` files under `SessionsDir()`.

What is missing is the last mile of *feel*, and it is all in the same
record:

- **which tab was front** (currently you come back to tab 0);
- **scroll offset per tab** — nothing persists it today (verified: no
  `scroll_pos` key anywhere). Store the transcript's vertical offset, or if
  that proves brittle across a re-render, store "scrolled to bottom" as a
  bool plus the offset, and prefer the bool when set — that is the case
  that actually matters;
- **the unsent draft** in the input box. Losing three paragraphs of
  half-typed prompt is the single most annoying loss in the current cycle
  and the cheapest to fix.

**Self re-exec: yes, and there is exactly one correct place for it.** Not
from a menu handler, and not from `QuitRequested()` — while `be_app` is
alive the roster still has the team registered, and `B_SINGLE_LAUNCH`
arbitration plus the window teardown are both in flight. The clean shape:

1. `MSG_RESTART` sets a process-global "relaunch after quit" flag (and the
   argv to use), then calls `be_app->PostMessage(B_QUIT_REQUESTED)`.
2. Normal quit runs: windows save their prefs records as they already do.
3. In `app_main_gui.cpp`'s `main()`, **after** the `BApplication` object is
   destroyed and the roster has deregistered, check the flag and
   `execv(argv[0], argv)`.

`exec` after teardown, not `Launch` before it. This inherits the
environment (which matters for the dev profile in §4), replaces the team so
there is no double instance, and cannot race the registrar. It also means
the "did prefs get written" question has the same answer it has for an
ordinary quit — no new path to get wrong.

**How a rebuild signals the running app.** Cheapest useful mechanism, and
it reuses machinery you already have: add the running executable's own node
to the `Watcher` with `B_WATCH_STAT`. `be_roster->GetRunningAppInfo(
be_app->Team(), &info)` already appears in the About handler
(`chat_window.cpp:2305`) and gives the `entry_ref`. A modification time
change on that node means a newer binary exists; surface it as a quiet,
non-modal affordance — a status-row note or a menu item that becomes
enabled, reading "Restart to pick up new build". Never restart
automatically: a build completing must not be able to discard a turn in
flight. Gate the affordance on no session being busy, or warn if one is.

Caveat to check: with install-to-temp+rename (§5) the running process keeps
the *old* inode, so you are watching a node that is no longer the one at
that path. A rename in the containing directory does still generate
`B_ENTRY_MOVED` / `B_ENTRY_REMOVED` to a `B_WATCH_DIRECTORY` watch on the
apps directory, so watch **the directory** as well as the node — or instead
of it. Verify which fires on Haiku before relying on either.

## 4. Coexistence: dev build alongside the installed one

**Processes: they can coexist; the rdef says `B_SINGLE_LAUNCH`
(`assets/claude-gui.rdef.in:23`), which is per-executable-file, not
per-signature — that is `B_EXCLUSIVE_LAUNCH`.** So `build/Claude` and
`$APPSDIR/Claude` are different files and both may run. ⚠️ Confirm on
Haiku (§6) rather than trusting the BeBook distinction; Haiku's registrar
is a reimplementation.

**Data: they collide badly, and this is the real problem.** Both binaries
compute every path from `paths::ConfigDir()`, which honours only `HOME`
(`paths.cpp:11`) — there is no override. So both instances share:

- **`gui_prefs.msg` — actively destructive.** Saving rewrites the file
  wholesale from the saving app's own window records. A dev instance
  quitting therefore *erases the installed instance's window layout*, and
  vice versa. This is not a theoretical race; it is the normal outcome of
  quitting one of two running instances.
- **the session store** — the same conversation open in both means two
  writers to one `.session` file, last-write-wins, silent history loss.
- **`credentials.json`** (`oauth.cpp:171`) — note this duplicates the
  `ConfigDir` logic rather than calling it. Refresh-token rotation by one
  instance leaves the other holding a token that is already spent.
- stats and logs, harmlessly.

**Mechanism, least invasive: one env var, honoured in one function.** Have
`paths::ConfigDir()` check `CLAUDE_CONFIG_DIR` first and return it when
set. That single change isolates prefs, sessions, history, skills, logs and
stats in one stroke, needs no new C++ elsewhere, is inert for every
existing user, and works for the CLI too.

Two riders:

- **Fix `oauth::CredentialsPath()` to call `paths::ConfigDir()`** instead of
  recomputing it. That duplication is a latent bug independent of this work
  (the two will drift), and leaving it means the dev profile silently keeps
  using production credentials — which is arguably convenient and
  definitely surprising. Dedupe, and document `cp credentials.json` as the
  one-time dev-profile setup. Predictable beats clever.

  > **Amended when built:** do *not* `cp credentials.json`. A copy puts
  > one refresh token in two profiles — the rotation hazard described
  > just above — and the first profile to refresh signs the other out.
  > The dev profile logs in on its own, once:
  > `CLAUDE_CONFIG_DIR=… build/claude login` (`make run-dev` prints this
  > when the profile has no credentials).
- **Give the dev build a distinct signature and title**, second priority.
  The `.rdef` is already generated from `.in` by `sed` token substitution
  (`Makefile:361-366`), so adding `@APP_SIG@` and an `@APP_NAME@` costs
  almost nothing, and `GUI_APP_SIG` is already a Make variable. Without it,
  Deskbar shows two identical "Claude" entries, notifications are
  attributed ambiguously, and `BMessenger(kAppSig)` may reach the wrong
  team. Not data loss, so it ranks below the env var — but it is what makes
  the arrangement pleasant rather than merely safe.

Then `make run-dev` is just: set `CLAUDE_CONFIG_DIR`, build, exec
`build/Claude`.

## 5. The busy-binary problem

`install-gui` does `install -m 755 "$(GUI_BIN)" "$(DESTDIR)$(APPSDIR)/Claude"`
(`Makefile:421`). `install` opens the destination with `O_TRUNC` and writes
in place — it does **not** rename. Against a *running* executable that is
the dangerous shape, because the kernel demand-pages text from that file:
pages not yet resident get read from the rewritten file, so the process is
executing a mixture of two builds. The failure mode is not a clean error
but `SIGSEGV`/`SIGBUS` at an unrelated place, minutes later — the worst
possible bug to debug, and one that will be mistaken for a real one.

**What I know:** install-to-temp-then-`rename()` is the correct fix, and it
is correct for a reason that does not depend on the OS: `rename()` replaces
the *directory entry*. The running process keeps its open reference to the
old inode, which stays alive until it exits; new launches get the new file.
Atomic, no window in which the path is missing or half-written. Same
filesystem required — a temp name beside the target, not `/tmp`.

Two details that matter: stamp `BEOS:ICON` and `BEOS:APP_SIG` on the temp
file **before** the rename, not after — otherwise there is an interval in
which the installed app has no icon or signature, and Tracker will cache
that. And run `mimeset -f` on the temp file too.

**What must be tested on Taurus, not assumed:** whether Haiku's VFS returns
`ETXTBSY` when opening a running executable for writing. Linux does; BeOS
did not; Haiku is a reimplementation and I will not guess. The distinction
changes only the symptom, never the fix:

- if it **fails** with `ETXTBSY`, today's `install-gui` is merely *annoying*
  (you must quit before installing) and the rename fix removes a papercut;
- if it **succeeds**, today's `install-gui` is silently *corrupting* running
  instances and the rename fix is urgent.

Test it early, because it decides the priority of item 2 below.

### Measured on Haiku (2026-09-29)

**No `ETXTBSY`: Haiku lets you write a running executable in place.**
But the premise above is wrong about `install`: GNU `install` unlinks the
destination and creates a new file, and so does the linker. Tested by
holding the old file open across each write and reading it back:

| writer                      | over a running binary                  |
|-----------------------------|----------------------------------------|
| `cp`, `cat > file`          | accepted, **same inode, rewritten**    |
| `install` (`install-gui`)   | new inode; the running copy is intact  |
| `ld` (`make`, `make gui`)   | new inode; the running copy is intact  |

So `install-gui` was never corrupting running instances, and rebuilding
`build/Claude` under a running dev GUI is safe. The hazard is real only
for a hand `cp` over an installed or running binary. (Beware a false
alarm when testing: with nothing holding the old file open, BFS can hand
the freed inode number straight to the new file.)

Item 3 was still done — temp name, stamp, `mimeset`, `rename` — for the
reasons that do not depend on this: the path is never missing or
half-written, and the app never appears without its icon and signature.

## 6. Prioritised changes, cheapest-useful-first

Makefile-only items are marked **[M]**; the rest are C++.

1. **[M]** Empirically settle two facts on Taurus: `install` over a live
   binary (`ETXTBSY` or not), and whether `build/Claude` and
   `$APPSDIR/Claude` really do run concurrently under `B_SINGLE_LAUNCH`.
   Half a day, and it re-orders the rest of this list.
2. `CLAUDE_CONFIG_DIR` in `paths::ConfigDir()`; `oauth::CredentialsPath()`
   dedup­ed onto it. **[M]** `make run-dev`. — Ends the `gui_prefs.msg`
   mutual clobber. Smallest change with the largest payoff; do it first
   regardless of what item 1 finds.
3. **[M]** `install-gui` → temp + stamp + `rename`. No C++.
4. Mutex around `ChatSession::fAgents` / `SetAgents()`. A real race today,
   independent of reloading, and it is a prerequisite for leaning on the
   reload path harder.
5. `skills::Registry` + `RegistryPtr`, mirroring `agents`; publish instead
   of mutate at `chat_session.cpp:1198`. Fixes the §0(b) race.
6. Watch the skills directories; reload in `_RefreshSessionList()` beside
   `agents::Load()`. Only now is this safe. Completes tier-A hot reload.
7. Restart fidelity: front-tab index, scroll offset (+ at-bottom bool),
   unsent draft — all into the existing per-window prefs record.
8. `MSG_RESTART` → flag → `execv` after `BApplication` teardown in `main()`.
9. Watch the binary's node and its directory; quiet "restart to pick up new
   build" affordance, gated on no busy session.
10. **[M]** Distinct dev signature/title via new `.rdef` tokens.
11. Style/grammar reload on change. Last; smallest real benefit.

Items 2–3 alone convert the cycle from "quit, install, relaunch, lose
everything" to "keep working in a dev profile that cannot hurt your real
one". Items 7–9 are what make it feel designed rather than tolerated.

**Progress (2026-09-29):**

- 1 — done. No `ETXTBSY`, but `install` and `ld` replace rather than
  rewrite (§5, "Measured"). `B_SINGLE_LAUNCH` is per executable file on
  Haiku: a second file with the same signature ran alongside the first,
  while relaunching the *same* file handed its argv to the running copy.
  So dev and installed builds coexist; item 10 stays a nicety.
- 2 — done. `CLAUDE_CONFIG_DIR` in `paths::ConfigDir()`;
  `oauth::CredentialsPath()` now calls it; `make run-dev`
  (`DEV_CONFIG_DIR`, default `~/config/settings/claude-cli-dev`).
  Verified: the dev GUI logs into its own profile and the real
  `gui_prefs.msg` is untouched.
- 3 — done. `install-gui` installs `.Claude.new`, stamps it, runs
  `mimeset -f`, then `mv` (one `rename()`).
- 4 — done in 31ee596: `fAgents` is guarded by `fIdentityMutex`.
- 5 — done. Skills are immutable snapshots, one per project skills
  directory (`skills::Load` / `ForProject`), installed per turn with
  `skills::ScopedSkills` beside `agents::ScopedRegistry`; window-side
  lookups (Skills menu, pin, run) scope to the window's project. The
  telemetry/lifecycle mutators update a skill in every set holding it.
  The CLI never installs a set and sees the last `Load()`, as before.
  A stress test that reloads under four reader threads gets ~6000 bad
  reads per run on the old code and none now.
- 6 — done. `_RearmWatches()` watches the user and project skills roots
  and, with files, each skill directory — a skill is a directory, so the
  root alone never sees `SKILL.md` edited in place. Measured with the real
  `watch::Watcher`: in-place edit, temp+rename save, new skill and
  deleted skill each produce node-monitor messages. `_RefreshSessionList()`
  reloads the project's set and rebuilds the menu; a running turn keeps
  the set it started with. **Not verified end to end in a live GUI**:
  `hey` got no reply from the test instance, so the menu could not be
  read back.
- **run-dev gotcha (measured):** `B_SINGLE_LAUNCH` is per file, so
  launching `build/Claude` while one is running — possibly on the real
  profile — hands the argv to it and exits; the dev profile is silently
  ignored. `make run-dev` now refuses in that case.
- 7 — done. Each window record gains `tab_state` (per tab: path,
  `at_bottom`, `top_offset`, `draft`) and `front_tab`; `open_tab` is
  unchanged, so older builds and older files still work. Scroll is kept
  as the character offset of the top visible line and applied by a
  one-shot timer after the first layout. A draft in a never-saved tab
  comes back in a blank tab. Verified by a restart round trip on a real
  GUI (seed the record, launch, quit, read back): front tab, draft and
  scroll (2000 → 1991, the start of that line) all survived.
- Test gotcha: a fresh profile has no credentials, so the GUI sits in the
  blocking sign-in dialog inside `ReadyToRun` and never builds a window
  — it neither answers `hey` nor saves prefs. Give a test profile a
  dummy `ANTHROPIC_API_KEY`. And a test window takes keyboard focus:
  don't run one on a desktop someone is typing on.
- 8 — done. File ▸ Restart posts `MSG_RESTART` to the app, which asks
  first if any turn is running (`ChatSession::AnyBusy`), sets a flag and
  quits normally; `main()` then `execv`s the executable, found from the
  app image rather than `argv[0]`, with no arguments — the layout comes
  back from prefs, and a Genio `--prompt` is not re-sent. A refused quit
  clears the flag. Verified with a window-less test app mirroring
  `main()`: after the `BApplication` is destroyed, exec re-registers the
  same team under a `B_SINGLE_LAUNCH` signature, keeps the environment,
  and finds its own path from `/`. **Not yet run as the real GUI** (it
  would take keyboard focus on a desktop in use).
- 9 — done (`build_watch.cpp`). Measured which events a replaced binary
  produces: a relink and `install-gui`'s rename give **nothing** on the
  running file's node (a new node lands at the path) and only
  REMOVED + CREATED/MOVED on its directory; `cp`/`touch` give node
  STAT_CHANGED and nothing on the directory. So both are watched, on a
  looper of its own; after 1.5 s of quiet the path's (node, mtime) is
  compared with the running build and `MSG_NEW_BUILD` goes to every
  chat window once per distinct build: File ▸ Restart becomes "Restart
  to Use New Build" and the front tab gets one line. Never restarts by
  itself. Verified window-less on the test app's own executable: no
  message when nothing or an unrelated file changes; exactly one each
  for relink+stamp, install+mv and touch. The quiet period counts from
  the link; stamps written after it are not waited on (in `make gui`
  they follow within milliseconds).
- 10 — done. The rdef template takes `@APP_SIG@`/`@APP_NAME@`; a dev-mode
  build is `…-claude-gui-dev`, "Claude (dev)", a release build the
  product. `install-gui` and `package` re-stamp their copies with the
  product signature (resources and attributes), whatever mode built
  them. The code reads its signature from its own resources
  (`identity::AppSignature`, before the BApplication exists), and the
  window title and About box say "Claude (dev)". Verified: build/Claude
  resource and attribute are `-dev`; an `install-gui` copy is the
  product in both; `AppSignature()` reads each stamping back correctly.
  Consequence: Genio's 'ASKP' (addressed to the product signature) never
  reaches a dev build — which is the point. The Deskbar entries are
  still both labelled "Claude": Deskbar shows the file name.
- 11 — **moot, not built.** `styling::CodeStyler` (the Genio theme and
  grammars) is loaded per window and handed to every tab, but nothing
  calls `CodeStyler::Apply` — it drives a Scintilla editor, which the
  transcript is not. Code blocks are coloured by `syntax_highlight.cpp`
  with compiled-in colours. Reloading files that never reach the screen
  would be theatre. Decide first: wire the theme into
  `syntax_highlight`'s colours (then reloading it is worth doing), or
  delete the unused loading.

## 7. To be checked on real Haiku, not reasoned about

- ~~`ETXTBSY` on writing a running executable (§5).~~ **Checked:** not
  refused; `install`/`ld` replace the file anyway (§5, "Measured").
- ~~`B_SINGLE_LAUNCH` semantics for two copies of one signature in
  different files (§4).~~ **Checked:** per file — they coexist (§6).
- Which node-monitor events actually arrive when a watched file is replaced
  by `rename()` (§3) — node-level, directory-level, or both.
- Whether a transcript's scroll offset survives re-render well enough to be
  worth restoring verbatim, or whether the at-bottom bool is the only part
  users notice (§3).
