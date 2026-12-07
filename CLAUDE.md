# CLAUDE.md

Guidance for Claude Code when working in this repository.

## Project

A native Claude CLI for Haiku OS. Single C++17 binary; runtime
dependencies are libcurl, OpenSSL, libedit, and nlohmann/json.
Targets Haiku x86_64 (primary) and macOS (dev/prototype only).

Source lives in `src/`. One translation unit per module; each module
is a `.cpp` + `.h` pair under a lowercase namespace matching the
filename (`tui::`, `repl::`, `tools::`, etc.). `main.cpp` is the
entry point and contains the REPL loop, tool dispatch, and Claude
API integration.


## Build & Test

```bash
# ── On Taurus (Haiku — canonical target) ──
make                     # dev build  → build/claude        (-O2)
make release             # opt build  → build-release/claude (-O3 -flto -s)
make test                # run tests
make install             # install to /boot/system/non-packaged
make install-gui         # install the GUI app (temp file + rename; safe while it runs)
make run-dev             # run build/Claude in its own profile (CLAUDE_CONFIG_DIR)
make package             # build HPKG (requires Haiku `package` tool)

# Static analysis and security audit
make lint                # cppcheck  — warning/performance/portability
make security            # flawfinder — CWE security audit (level 3+)
make security-full       # flawfinder — full scan (level 2+)
make check               # lint + security in sequence (CI / pre-release)

# ── macOS / nix (prototype only) ──
nix develop              # enter dev shell (curl, openssl, libedit, nlohmann_json)
nix develop -c make      # build
nix develop -c make test # test
```

Build artifacts go to `build/` (dev) or `build-release/` (release).
The Makefile uses `pkg-config` for all dependency flags and works
with both gcc (Haiku) and clang (macOS/nix) without modification.


## Source Layout

```
src/
  main.cpp       — entry point, REPL loop, Claude API, tool dispatch
  tui.cpp/h      — terminal UI: color, spinner, markdown renderer,
                   status bar (DECSTBM), select_option menu
  repl.cpp/h     — libedit wrapper: line editing, history, tab
                   completion, bracketed paste, multi-line input
  tools.cpp/h    — tool registry, permission checks, previews
  commands.cpp/h — slash-command dispatch (/help, /model, /compact…)
  hooks.cpp/h    — lifecycle hooks (SessionStart, PreToolUse, etc.)
  mcp.cpp/h      — MCP stdio-transport client
  oauth.cpp/h    — OAuth 2.0 + PKCE flow
  paths.cpp/h    — platform config/data paths
  prepared_compaction.cpp/h — prepared-compaction band policy, history
                   fingerprint and splice (pure, unit-tested)
  compaction_pass.cpp/h — the background summarisation pass and the state
                   it shares with the session loop
  skills.cpp/h   — skill library: load, expand, usage lifecycle,
                   authoring gate (Validate) and Save
  skill_review.cpp/h — post-turn skill review: trigger + review prompt
  stats.cpp/h    — per-turn token accounting
  notify.cpp/h   — Haiku BNotification wrapper
  telegram.cpp/h — Telegram bridge (optional)
tests/           — shell-based functional tests
ci_scripts/      — test.sh and release helpers
docs/            — GIT_WORKFLOW.md, ROADMAP.md, claude.1 man page
assets/          — claude-icon.hvif (Haiku vector icon)
.claude/
  agents/        — the project team (tracked in git)
  skills/        — project-specific procedures (tracked in git)
  board/         — transient task cards (ignored)
  reports/       — generated run reports (ignored)
```


### Project team and skills

Agent roles and skills are loaded from two places and merged: the user
library under `~/config/settings/claude-cli/{agents,skills}/` and the
project's `.claude/{agents,skills}/`. The project copy wins on a name
collision (`agents::Load()` keeps the last of each name), so a repo can
tailor a generic role without touching the user's library.

The team lives in the repo so it travels with a clone and is reviewed
like any other project file. `.gitignore` ignores `.claude/*` and then
re-includes `agents/` and `skills/`; `board/` and `reports/` stay local
because they are per-run state, not project definition. If you add a
new shareable subdirectory, add a matching `!` negation — a bare
`.claude/` would stop git descending at all, which is why the rule is
written as `/*` plus negations.


## Tools

The tool registry lives in `src/tools.cpp`. Current tools, grouped by
what they are trusted to do:

| Tool | Prompts? | Plan-safe | Notes |
|---|---|---|---|
| `Read`, `Glob`, `Grep`, `WebFetch`, `WebSearch` | no | yes | inspection only |
| `TodoRead`, `TodoWrite` | no | yes | in-process list |
| `Task` | no | yes | blocking sub-turn, `include_tools=false` |
| `StartTask`, `TaskStatus` | no | yes | detached sub-turn with **read-only** tools + collection |
| `ReadOnlyShell` | no | yes | argv allowlist, **no shell** |
| `Skill` | only if body runs shell | yes | `!\`cmd\`` suppressed in Plan Mode |
| `Query`, `ReadAttr` | no | yes | Haiku BFS, read side |
| `Bash`, `Write`, `Edit` | **yes** | no | can mutate anything |
| `WriteAttr` | no | no | gated to the `claude:*` namespace |
| `IndexAttr` | **yes** | no | mutates volume-wide BFS state |
| MCP tools | **yes** | no | external, unaudited |
| `Ask`, `Assign`, `Report` | no | no | GUI-only (hooks live there) |
| `WriteSkill` | no | no | writes a SKILL.md only; gated by `skills::Validate` |

`IsReadOnly()` is a **positive allowlist** and is what Plan Mode trusts
to decide what may run unsupervised. Never mark a tool read-only that
could be talked into mutating something — a bypassable `true` here is
worse than not having the tool.

### Adding a tool

A new tool must be registered in **seven** places, the first six all in
`src/tools.cpp`:

1. `Definitions()` — the JSON schema sent as the API `tools` parameter.
2. `Run()` — dispatch by name.
3. `RequiresPermission()` — whether the user is prompted.
4. `IsReadOnly()` — what Plan Mode trusts.
5. `Preview()` — multi-line "what this would do", shown above the prompt.
6. `ArgSummary()` — one-line summary for the CLI status row, GUI tool
   log and Telegram bridge.
7. The role allow-lists in `.claude/agents/*` (`tools:`) and the table
   above.

A role with no `tools:` key gets every tool; listing any tool makes the
list exhaustive for that role.

### ReadOnlyShell: why there is no shell

`ReadOnlyShell` exists so a shell is usable in Plan Mode and without a
permission prompt. It can only honour that by **never running a shell**:
the command string is tokenised in-process and `execvp`'d directly.

An allowlist applied to a string handed to `sh -c` cannot be made
read-only — `$(...)`, backticks, `>`, `;`, `|` all reach arbitrary code,
and Haiku has no seccomp or sandbox to fall back on. So shell
metacharacters are **refused** rather than escaped: there is nothing to
interpret them, and their presence means the caller expected a shell and
the command would silently not mean what it says.

Two enumerations in `run_readonly_shell` carry the whole guarantee and
are **load-bearing, not decoration**:

- `kReadOnlyPrograms` — which programs may be exec'd at all.
- `kFindFlags` — `find`'s permitted flags. `find` is the one entry that
  is not read-only by itself: it has a built-in exec (`-exec`,
  `-execdir`, `-ok`, `-okdir`), a built-in delete (`-delete`) and file
  writers (`-fprintf`, `-fls`, `-fprint`). The list is an *allowlist* so
  that a future `find` growing a new escape is refused by default.

Adding a program here asserts that **no combination of its flags** can
write, spawn or escape. `git` was considered for v1 and deliberately
left out: it is arbitrary code execution before you reach a subcommand
(`git -c alias.x='!sh -c …' x`, `--exec-path`), so allowing only
`log`/`status`/`show`/`diff` is not sufficient. `git log` through `Bash`
is one prompt away.

### StartTask: detached sub-turns

`Task` blocks, and is implemented inline in the `SendWithTools` loop in
`api.cpp` — it can just call `SendConversation` and wait, because
stalling the parent turn is the point. `StartTask` cannot, so the
sub-turn machinery lives in `src/subagent.cpp` where a worker thread can
reach it. **`Task` is deliberately unchanged.**

Three things there are easy to get wrong:

- **Spawn parameters** (auth, model, system prompt) are thread-local via
  `subagent::ScopedSpawnParams`, installed by `api::SendWithTools`. A
  process-wide global would let one GUI tab's `StartTask` run with
  another tab's model. Installing it in the one function both front-ends
  funnel through is why `StartTask` works in the CLI *and* the GUI with
  no front-end code.
- **A sub-agent must not inherit the caller's identity.** In the GUI a
  turn's system prompt opens with the caller's name and role persona, so
  `Task` and `StartTask` build on the *role-free* base a `ChatSession`
  installs (`subagent::ScopedInheritedSystem`), via the shared
  `subagent::SubAgentSystem`. Building on the turn's own prompt made
  every sub-agent the caller again (the "scrum master" bug).
- **`tools::Context` is thread-local**, so a fresh thread inherits
  nothing and would resolve relative paths against the process cwd — in
  the GUI, wherever the app was launched from. It is copied explicitly
  at spawn. `Context::todos` is borrowed from the parent session and is
  deliberately **not** carried across, since a detached task may outlive
  it.
- **The sub-turn has its own tool loop, read-only tools only.**
  `subagent.cpp` `kSubAgentTools`, narrowed by the role's allow-list,
  run under plan mode and re-checked against `IsReadOnly()` and
  `RequiresPermission()` per call. That is what keeps StartTask
  `IsReadOnly()`. It is deliberately *not* `api::SendWithTools`, which
  flushes the terminal and installs the process-wide Esc guard — fatal
  from a background thread in the CLI. The result ends with the list of
  tool calls made, so a caller can tell checked from unchecked. A role
  granted `StartTask` implicitly gets `TaskStatus` (`ToolAllowList`).
- **`StartTask` with `person` hands the task to a colleague** — a
  non-blocking Ask. `ChatSession`'s hand-over hook resolves and claims
  them with the same helper as Ask (`claimColleague`), then runs
  `RunDelegatedTurn` on a detached thread and files the reply with
  `subagent::Complete`. The claim is what keeps their session alive;
  their Stop cancels it; the asker's plan mode applies, so it stays
  read-only in Plan Mode. GUI-only (no hook in the CLI).
- **A handed-over task gets a board card, and the board it goes on is the
  caller's.** `subagent::BeginOnBoard` posts it `Doing` *before* the work
  starts, and `subagent::Complete` closes it — the reply under
  `---- done ----`, or the reason under `---- failed ----` for a task that
  failed, was refused or was killed. A failure must never leave a Done
  note: "done" is what a reader skims a board for. The project root is
  passed in from the calling session on the calling thread, never derived
  from the front window — the registry is process-wide and the GUI has
  several project windows open, so anything window-derived would file one
  project's task under another. A board that cannot be written costs the
  card, not the work. Assign's cards are untouched and still post `Todo`,
  waiting for the user to start them.
- **Abandonment is documented behaviour.** Worker threads are detached;
  when the session ends or the user hits Stop, in-flight sub-tasks are
  dropped, not waited for. A join there would turn tab-close into a
  hang. Completed results stay retrievable for the life of the process
  (collecting does not consume), capped at 256 entries with at most 8
  running.

### The post-turn skill review

Skills are created by two mechanisms, not one. The system prompt tells
the model to write a skill as it finishes something non-trivial
(`skills::SystemBlock()`), and `subagent::StartSkillReview()` runs a
second pass over the finished transcript after the reply has gone out.

The second exists because the first has a structural flaw: an inline
instruction competes with the user's task for attention and context, so
it is dropped exactly on the long, tangled turns most worth capturing.
The prompt-only version is cheapest to ignore precisely when it matters.
Policy and prompt live in `src/skill_review.{h,cpp}`; the spawn lives in
`subagent.cpp` because it needs `tl_params`, `RunToolLoop` and
`DiscardSink`.

Five things there are load-bearing:

- **It fires from exactly one place** — the clean `end_turn` exit of
  `api::SendWithTools`. The interrupt, transport-error and
  iteration-cap exits all return early and deliberately skip it. A turn
  the user killed, or one cut off mid-investigation, contains no
  finished procedure; reviewing it invites the "wrote a sequence of
  failures up as a workflow" outcome the review prompt spends a
  paragraph forbidding.
- **The trigger counts ALL tool rounds** (`tool_rounds`), not the
  mutating ones `iterations_used` charges against the budget. A turn
  that spent fifteen rounds reading its way to an understanding changed
  nothing and is rightly refunded against the iteration cap, but its
  route is the thing worth recording. Threshold is
  `skill_review_interval` (default 10, `0` disables), applied in
  `config::ApplyToolPolicy` — the one function both front-ends run with
  a parsed `Config`, which is why this works in the CLI *and* the GUI
  with no front-end code.
- **The review may write, and that is the one exception to read-only.**
  `RunToolLoop` takes an optional `ToolWriter` that gets first refusal
  on a call and, when it handles one, bypasses the `IsReadOnly()` /
  `RequiresPermission()` re-checks. It is null for every other caller,
  so `StartTask`'s sub-agents stay exactly as read-only as before and
  `StartTask` stays `IsReadOnly()`. The review's writer handles
  `WriteSkill` and nothing else; `Write`, `Edit` and `Bash` are refused
  to it as to any sub-agent. **Do not pass a `ToolWriter` from anywhere
  else** — a second caller is how that guarantee stops being one.
- **`WriteSkill` is reimplemented inside the review, not taken from
  `tools::SetSkillHook`.** The GUI's hook resolves the writing session
  from a thread-local (`tl_current`) that a detached review thread does
  not have, so going through it would fail in the GUI and succeed in the
  CLI. The skills directory and role are captured on the turn's thread,
  while the scopes that answer them are still installed, and the review
  calls `skills::Validate` / `skills::Save` directly.
- **It costs a real model turn over the whole transcript** — the most
  expensive thing in the file, which is why it is rate-limited by tool
  rounds rather than run after every turn. It is spawned after the final
  text has reached the sink, on a detached thread, so it adds nothing to
  the latency the user feels, and it is abandoned on exit like any other
  sub-task. Outcome goes to the log, not the screen: the turn is over and
  the user has moved on. The visible result is a skill appearing in
  `/skills`.

### Writing a skill: the authoring gate

`skills::Validate()` is the quality gate every authoring path goes
through, and `skills::Save()` enforces its blocking findings itself so no
caller can bypass it. A skill is written once and then followed, unread,
by every later session — a bad one is worse than none.

Blocking: missing or unsafe name (>64 chars, path separators, leading dot
or `-`), missing body or one over 100,000 chars, missing description, and
**a description over 60 characters**. That last one is hard rather than
advisory on purpose: `SystemBlock()` puts every description into the
cached prefix of every request, so an overlong one is paid for forever,
by every session, for a skill nobody may invoke.

Advisory findings are returned to the author rather than dropped — the
moment it is writing the skill is the only moment anyone can act on them:
oversized body (>24,000 chars), no "When to use" section, marketing words
in the description, a body thick with issue references (narrating one
incident instead of stating a rule that outlives it), and a name
describing today's task rather than a class of work.

Both prompts also carry **do-not-capture** rules, terse in
`SystemBlock()` and in full in `skill_review::BuildPrompt()` (the system
prompt is in every cached prefix; the review prompt is paid for only when
a review runs). Create-by-default without them will fossilise a dead end:
no environment-specific breakage, no "tool X does not work" verdicts —
which harden into refusals cited against itself long after the cause is
fixed — no transient errors that resolved on retry, and above all no
procedure that was never actually got working.


### Prepared compaction

Auto-compact fires in `session.cpp` after a turn whose input tokens cross
`compact_auto_threshold` (80% of the window). `prepared_compaction.{h,cpp}`
plus `compaction_pass.{h,cpp}` let that crossing cost no model call: entering
the band below the trigger starts the summarisation in the background, and
crossing it splices the finished result.

It does **not** compact more often, and must not be changed to. The
threshold is untouched; only the latency moves. Every compaction rewrites
the prompt prefix and invalidates the provider prompt cache, which is why
the aggressive rolling variants in the agent this was modelled on ship
disabled.

Five things there are load-bearing:

- **The split between the two modules is about testability.**
  `prepared_compaction` is pure — band policy, fingerprint, splice — and
  links into a unit test on its own. `compaction_pass` owns the thread and
  the API call. Do not give `prepared_compaction` a dependency; the reason
  the off-by-one-prone parts have tests at all is that they have none.
- **The thread is not in `session.cpp`, deliberately.**
  `tests/local_worker_test.sh` asserts `session.cpp` contains no
  `std::thread`, guarding the removal of an older async turn worker. A
  background compaction is not a turn, so the letter of that guard does not
  apply — but its intent, a session loop that is single-threaded and
  readable, is worth more than putting the thread where the trigger is.
  `session.cpp` calls `MakeState` / `Start` / `TryApply` / `Discard` and owns
  no concurrency primitives.
- **The splice carries a verbatim tail.** The summary describes history as
  it stood when the pass began, so splicing it alone would silently discard
  whichever turns ran while it worked. `messages[prefixLen..]` follows the
  summary. `IsValid` also refuses a tail that does not start with a user
  message: a boundary inside a tool round would summarise an assistant
  `tool_use` away and leave its `tool_result` orphaned, which the API
  rejects. That check is a backstop — `prefixLen` is only ever captured at a
  turn boundary, because the role check cannot tell a `tool_result` message
  from a typed one.
- **The pass is tools-free, and cannot be otherwise.** The synchronous
  `/compact` prompt also asks the model to persist `claude:summary`
  attributes, which needs the tool loop. `api::SendWithTools` installs the
  process-wide Esc guard and flushes the terminal — fatal from a CLI worker
  thread, the same reason `subagent.cpp` runs its own loop. And that loop is
  no way round it: `WriteAttr` is in neither `kSubAgentTools` nor
  `IsReadOnly()`, and a second `ToolWriter` caller is forbidden above. So a
  compaction served from a prepared summary **skips the attribute write**.
  The synchronous path is unchanged and still does both; what is lost is an
  opportunistic write at some compactions, which is cheaper than widening
  what a sub-agent may do.
- **State is shared by `shared_ptr` because abandonment is normal.** The
  user can `/exit` while a pass is in flight; a thread writing into
  `InteractiveLoop`'s frame after that is a use-after-free. A stale waiting
  summary is also discarded when the next pass is considered and when the
  synchronous path takes over — without that, one unusable result blocks
  every later pass for the rest of the session (regression-tested).

The GUI has **no** automatic compaction at all — `/compact` there is manual
(`ChatTabView::LaunchCompact`). Wiring prepared compaction into it means
first deciding that the GUI should auto-compact, which is a product change,
not parity.


## Code Style

This project follows the **Haiku Coding Guidelines**:
https://www.haiku-os.org/development/coding-guidelines

Key rules in practice:

- **Indentation**: tabs, not spaces.
- **Braces**: opening brace on the same line for control flow; own
  line for function/class/namespace bodies (Haiku style).
- **Naming**:
  - Types and classes: `PascalCase` (`MarkdownRenderer`, `Spinner`)
  - Functions and methods: `PascalCase` (`SendRequest()`, `RenderLine()`)  
    *Exception*: free functions inside anonymous namespaces that are
    purely internal helpers may use `snake_case` to match the C
    stdlib idiom already present in the codebase (`wrap_for_readline`,
    `display_width`, etc.). New public API should use `PascalCase`.
  - Variables and parameters: `camelCase` (`lineBuffer`, `chosenIdx`)
  - Member variables: `f` prefix (`fWindow`, `fLabel`) — apply to
    new classes; existing plain members in structs are grandfathered.
  - Constants: `kPascalCase` (`kStatusBarRows`, `kEndLen`)
  - Namespaces: `lowercase` matching the filename (`tui`, `repl`)
  - Macros: `ALL_CAPS` (avoid where possible; prefer `constexpr`)
- **Comments**: full sentences, period at end. Public functions and
  non-trivial logic get a comment. Prefer a block comment above the
  function over inline commentary scattered through the body.
- **`extern "C"`** blocks for libedit callbacks (already established).
- **`nullptr`** over `NULL`; `static_cast<>` over C casts.
- **RAII** for all resources; no naked `new`/`delete` in new code.
- **`#pragma once`** is fine; the codebase uses `#ifndef` guards —
  stay consistent with the existing file when editing it.

Use **conventional commits** for commit messages:
`feat:`, `fix:`, `refactor:`, `docs:`, `build:`, `test:`, `chore:`


## Git Workflow

- **`dev`** — active development; all work lands here.
- **`main`** — stable releases only; never commit directly.
- Tags: `v{MAJOR}.{MINOR}.{PATCH}` semantic versioning.

### Release checklist (in order)
1. `bash ci_scripts/test.sh` && `make test-unit` — all tests must pass
2. **Version bump** — `VERSION` is the single source of truth. The Makefile
   reads it into `PKG_VERSION` and passes it to the compiler as
   `-DCCH_VERSION`, which `src/config.cpp` assigns to `kVersion`. Edit
   `VERSION` only; never hand-edit the Makefile or `config.cpp`.
3. Update `CHANGELOG.md` — retitle `[Unreleased]` to `## [x.y.z] - YYYY-MM-DD`,
   then `make version-check` (fails if VERSION has no matching section).
4. **Verify the version reached the binary** — `CCH_VERSION` is a compiler
   flag, so bumping `VERSION` invalidates no object files and an incremental
   build will relink stale objects reporting the OLD version while the HPKG
   advertises the new one. Grepping cannot detect this (`PKG_VERSION` reads
   as `$(shell cat VERSION)`, `kVersion` as `CCH_VERSION`). The only reliable
   check: `rm -rf build build-release && make && ./build/claude --version`.
5. `git add VERSION CHANGELOG.md && git commit -m "docs: changelog for vx.y.z"`
6. `make release` — verify the optimised binary builds and also reports x.y.z
7. `git push origin dev` — let CI validate before `main` moves
8. `git checkout main && git merge --no-ff dev -m "Merge dev for vx.y.z"`
9. `git tag -a vx.y.z -m "Release vx.y.z — <one-line summary>"`
10. `git push origin main --tags` — tag push runs the full packaging build
11. `git checkout dev`

Full worked example in `docs/GIT_WORKFLOW.md`. `origin` (Gitea) is the
release remote; the `github` mirror is not part of this procedure.

CI (Gitea Actions, `.gitea/workflows/build-test.yml`) builds and
tests every push by SSHing to Taurus (real Haiku hardware).


## Haiku-Specific Notes

- **BFS extended attributes**: use `ReadAttr`/`WriteAttr`/`Query`
  tools for file metadata. Always check `claude:summary` with
  `ReadAttr` *before* reading a source file — summaries cost ~10–30
  tokens vs. thousands for a full read. Write a `claude:summary`
  after reading a file for the first time so future sessions can skip
  the full read. Only write in the `claude:*` namespace; never
  overwrite `BEOS:*`, `MAIL:*`, `Audio:*`, or other system attributes.
- **`addattr`**: the Makefile stamps `BEOS:ICON` (HVIF) and
  `BEOS:APP_SIG` onto the binary at link time. This is Haiku-only;
  the step is skipped gracefully on macOS.
- **`notify.cpp`**: wraps `BNotification` for desktop alerts. Guard
  any Haiku Kit includes behind `#ifdef __HAIKU__` if they appear
  in headers shared with the macOS build.
- **Paths**: `paths::config_path()` returns the Haiku-native
  `~/config/settings/claude-cli/` on Haiku and falls back to
  `$XDG_CONFIG_HOME` / `~/.config/claude-cli/` elsewhere.
  `$CLAUDE_CONFIG_DIR` overrides both — prefs, sessions, logs *and*
  credentials. `make run-dev` uses it so a dev GUI cannot rewrite the
  installed app's `gui_prefs.msg`. Give a dev profile its own `login`;
  never copy `credentials.json` into it (shared refresh token).


## Files with Existing `claude:summary` Attributes

Check these with `ReadAttr` before opening the full file:

```
src/main.cpp        src/tui.cpp         src/tui.h
src/repl.cpp        src/repl.h          src/tools.h
src/paths.cpp       src/notify.cpp      src/notify.h
src/stats.h         src/telegram.cpp    src/telegram.h
src/skills.h        src/skill_review.h  src/skill_review.cpp
Makefile            README.md
ci_scripts/test.sh  docs/GIT_WORKFLOW.md  docs/ROADMAP.md
tests/bfs_tools_test.sh
```
