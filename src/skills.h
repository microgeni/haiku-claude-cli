#ifndef HAIKU_CLAUDE_CLI_SKILLS_H
#define HAIKU_CLAUDE_CLI_SKILLS_H

#include <memory>
#include <optional>
#include <string>
#include <vector>

// Agent Skills — Claude Code parity.
//
// A skill is a directory named <skill-name> containing a SKILL.md
// entry point. SKILL.md has two parts: optional YAML frontmatter
// between `---` markers, and a markdown body with the instructions
// Claude follows when the skill runs.
//
// Frontmatter fields (all optional):
//   name                      Display name; defaults to the directory.
//   description               What the skill does / when to use it.
//                             Surfaced to the model so it can invoke
//                             the skill automatically.
//   disable-model-invocation  When true the skill is user-invoke-only
//                             (typed as /skill-name); the model never
//                             triggers it. Defaults to false.
//   allowed-tools             Space- or comma-separated tool allow list
//                             (informational; advertised in the body).
//
// The body supports two expansions, applied when the skill is invoked:
//   {{args}}      replaced by the text following /skill-name.
//   !`shell cmd`  replaced by the command's stdout (dynamic context
//                 injection), so the instructions arrive with live
//                 data already inlined.
//
// Skills are loaded from the user dir (<ConfigDir>/skills) and the
// project dir (./.claude/skills). Project skills override user skills
// of the same name. A skill can be invoked directly with /skill-name,
// and — unless disable-model-invocation is set — the model can choose
// to invoke it via its description.
namespace skills {

struct Skill {
	std::string name;                 // invocation name (directory or `name`)
	std::string description;          // for model-invocation / listings
	std::string body;                 // raw markdown body (pre-expansion)
	std::string dir;                  // skill directory (for supporting files)
	std::string allowedTools;         // raw allowed-tools string, if any
	bool        disableModelInvocation = false;

	// The role this skill belongs to, from the `role:` frontmatter key.
	// Empty means shared: every person sees it. A named role means only
	// people in that role get it in their prompt — the same scoping roles
	// already apply to tools (ChatSession::_AllowedTools).
	std::string role;

	// Usage telemetry, read from BFS attributes on SKILL.md (Haiku
	// only; zero/default elsewhere). See the Usage section below.
	int32_t     uses     = 0;         // claude:skill_uses
	time_t      lastUsed = 0;         // claude:skill_lastused (0 = never)
	std::string state;                // claude:skill_state ("" = active)
	bool        pinned   = false;     // claude:skill_pinned
};

// ── Thread safety ───────────────────────────────────────────────────
//
// Every function here may be called from any thread. A loaded set is
// an immutable snapshot, replaced whole by Load() and by the telemetry
// and lifecycle mutators (which update the skill in every set holding
// it — the user library is in all of them), never edited in place — so nothing handed out
// can change or dangle under its reader. That is why All() and Find()
// return COPIES: a reference into the set would be exactly the bug this
// replaced, a worker's WriteSkill reloading the vector under another
// conversation's prompt.
//
// ── Which set: per project ──────────────────────────────────────────
//
// A loaded set is the user library merged with one project's skills.
// Sets are cached per project skills directory, and every function below
// reads the set INSTALLED ON THE CALLING THREAD (ScopedSkills), else the
// process default — the last Load(). The CLI never installs one, so it
// sees exactly what it always did. The GUI installs its project's set
// for each turn and for window-side lookups, so two project windows no
// longer see whichever of them loaded last. Mirrors agents::Registry.
struct Snapshot;
using SnapshotPtr = std::shared_ptr<const Snapshot>;

// (Re)scan the user and project skill directories and publish the
// result: cached for `projectDir` and made the process default. Safe to
// call repeatedly, from any thread. If this thread has a set installed
// for the same project, it is moved to the new one too — a turn that
// writes a skill can use it in the same turn.
SnapshotPtr Load(const std::string& userDir, const std::string& projectDir);

// The cached set for a project ROOT (its .claude/skills plus the user
// library), scanning it on first use. Empty root = the user library
// alone — never "whatever was loaded last".
SnapshotPtr ForProject(const std::string& projectRoot);

// Install `set` on this thread for a scope, restoring the previous one
// on exit. Mirrors agents::ScopedRegistry: a worker installs its
// project's set for the length of a turn.
class ScopedSkills {
public:
	explicit ScopedSkills(SnapshotPtr set);
	~ScopedSkills();
	ScopedSkills(const ScopedSkills&)            = delete;
	ScopedSkills& operator=(const ScopedSkills&) = delete;

private:
	SnapshotPtr fPrev;
};

// All loaded skills, sorted by name. A copy of the current snapshot.
std::vector<Skill> All();

// Sorted skill names (for tab completion / listings).
std::vector<std::string> Names();

// Look up a skill by name: a copy, or nullopt when absent.
std::optional<Skill> Find(const std::string& name);

// True when the named skill's body contains at least one !`cmd`
// dynamic-context marker — i.e. expanding it will execute shell.
//
// Typing /skill-name is explicit user consent to run that skill, but the
// model invoking it via the Skill tool is not, so the tool layer uses
// this to decide whether the call needs a permission prompt. Returns
// false for unknown skills.
bool BodyRunsShell(const std::string& name);

// Expand a skill body into a ready-to-send user message: substitutes
// {{args}} and runs any !`cmd` dynamic-context lines, replacing each
// with the command's stdout. Returns the expanded text. `found` is set
// to false (and the empty string returned) when no such skill exists.
//
// When `runShell` is false the !`cmd` markers are replaced with a
// placeholder instead of being executed. Plan mode uses this so the
// model can read a procedure without the act of reading it running
// commands — the read-only guarantee has to hold here too.
std::string Expand(const std::string& name, const std::string& args, bool& found,
                   bool runShell = true);

// A block for the system prompt describing model-invocable skills and
// how to create new ones.
//
// The index of existing skills is omitted when none are invocable, but
// the "creating skills" guidance is always present — a fresh install
// with no skills is precisely when the model needs to know the
// capability exists. Returns a non-empty string in all cases.
std::string SystemBlock();

// ── Usage telemetry and lifecycle ───────────────────────────────────
//
// Every invocation of a skill bumps two BFS attributes on its
// SKILL.md: a counter and a timestamp. Storing this in attributes
// rather than a sidecar JSON file means the data is queryable
// (`Query claude:skill_lastused < ...`), visible in Tracker, and
// survives the file being moved or copied — and it costs no parsing
// on load.
//
// Attributes written (all Haiku-only; no-ops elsewhere):
//   claude:skill_uses     int32   total invocations
//   claude:skill_lastused int64   unix seconds of the last invocation
//   claude:skill_state    string  "active" | "stale" | "archived" | "garbage"
//   claude:skill_pinned   bool    true = exempt from auto-transitions
//
// Lifecycle mirrors the states above: a skill unused for longer than
// the stale threshold becomes "stale"; past the archive threshold,
// "archived"; past the garbage threshold, "garbage". Pinned skills
// never transition. Archived skills stay on disk and stay invocable by
// name — they are only dropped from the system prompt, which is the
// thing that costs tokens on every request.
//
// "garbage" is the one state that leads to deletion, and it is a MARK,
// not the deletion itself: CollectGarbage() is a separate sweep. The
// two run in the order sweep-then-mark, so a skill marked garbage in
// one run is only removed by a LATER one. That gap is deliberate — it
// is the window in which using the skill once revives it, and it means
// no skill is ever created, marked and deleted without the user having
// had a chance to see it.

// Record one invocation of `name`: bump the counter, stamp the
// timestamp, and clear any stale/archived state (using a skill
// revives it). No-op when the skill doesn't exist or on non-Haiku.
void RecordUse(const std::string& name);

// Recompute lifecycle states from the last-used timestamps and write
// back any that changed. Skills that have never been used age from
// their SKILL.md modification time, so a freshly written skill is not
// immediately marked stale. Pinned skills are skipped. Returns the
// number of skills whose state changed.
int ApplyLifecycle(int staleAfterDays = 30, int archiveAfterDays = 90,
                   int garbageAfterDays = 180);

// Delete every skill currently marked "garbage", directory and all.
// Pinned skills are never touched, and neither is anything in another
// state — this sweeps only what a previous ApplyLifecycle marked.
//
// Returns the names removed, so the caller can log them: a skill
// disappearing with no record would be indistinguishable from a bug.
std::vector<std::string> CollectGarbage();

// The role whose skills should appear in the system prompt on THIS
// thread. Installed for the length of a turn, like api::ScopedCancelFlag
// and agents::ScopedRegistry — which is how SystemBlock() can be
// role-aware without every caller having to thread a role through.
// With none installed, every skill is in scope (the CLI's behaviour,
// unchanged).
class ScopedRole {
public:
	explicit ScopedRole(const std::string& role);
	~ScopedRole();
	ScopedRole(const ScopedRole&)            = delete;
	ScopedRole& operator=(const ScopedRole&) = delete;

private:
	std::string fPrev;
	bool        fPrevSet = false;
};

// True when `skill` is in scope for `role` — i.e. the skill is shared
// (no role of its own) or belongs to that role. Case-insensitive.
bool InScopeForRole(const Skill& skill, const std::string& role);

// The role installed on this thread by ScopedRole, or "" when none is.
// Lets a caller leaving the thread — the post-turn skill review — capture
// whose library it should write to while the scope is still in place.
std::string CurrentRole();

// Pin / unpin a skill (exempt it from automatic transitions).
// Returns false when no such skill exists.
bool SetPinned(const std::string& name, bool pinned);

// ── Authoring ───────────────────────────────────────────────────────
//
// Until now the only way to write a skill was the Write tool, which
// meant a role without Write could not record a procedure even for
// itself — and the roles whose work is most worth capturing
// (verification, the tech lead) are exactly the ones deliberately
// denied Write so they cannot touch source. Save() is the programmatic
// path, so the capability can be granted on its own.

// <projectRoot>/.claude/skills — the project's skill library. Unlike
// ProjectSkillsDir(), which is relative to the process working
// directory, this is derived from an explicit root: a GUI window's
// project is not necessarily the process cwd.
std::string SkillsDirFor(const std::string& projectRoot);

// True when `name` is safe to use as a skill directory: non-empty, no
// path separators, no leading dot, no "..", and nothing but letters,
// digits, '-' and '_'. A skill name becomes a directory and a slash
// command, so both have to hold.
bool ValidName(const std::string& name);

// ── Authoring quality gate ──────────────────────────────────────────
//
// A skill is written once and then followed, unread, by every later
// session — so a bad one is worse than none. These limits are the
// difference between a procedure and a dumped transcript.
//
// The description budget is the load-bearing one: SystemBlock() puts
// every skill's description into the cached prefix of EVERY request, so
// an overlong description is a cost paid forever, by every session, for
// one skill nobody may invoke. It is therefore a hard reject, not a
// warning.
constexpr size_t kMaxNameLength        = 64;
constexpr size_t kMaxDescriptionLength = 60;
constexpr size_t kMaxBodyChars         = 100000;  // hard stop, ~36k tokens
constexpr size_t kBodySoftBudgetChars  = 24000;   // advisory: ~200 lines

// One authoring finding. `blocking` findings must be fixed before the
// skill can be written; the rest are advice handed back to the author,
// which is the only moment anyone is in a position to act on it.
struct Finding {
	bool        blocking = false;
	std::string rule;      // short stable id, e.g. "description-length"
	std::string message;   // what is wrong and what to do instead
};

// Check a skill about to be written. Returns every finding, blocking
// ones first. An empty result means it is clean.
//
// Deliberately separate from Save() so a caller can report the reasons:
// Save() returns only a path and so can never explain a refusal.
std::vector<Finding> Validate(const std::string& name,
                              const std::string& description,
                              const std::string& body);

// True when any finding in `findings` is blocking.
bool HasBlocking(const std::vector<Finding>& findings);

// Render findings as lines for a tool result ("- rule: message").
std::string FormatFindings(const std::vector<Finding>& findings);

// Write (create or replace) <skillsDir>/<name>/SKILL.md with the given
// frontmatter and body. `role` empty writes no `role:` key, i.e. a
// skill everyone sees. Creates directories as needed.
//
// Refuses when Validate() reports a blocking finding, so no path can
// write a skill that the gate would reject. Callers wanting to TELL the
// author why should call Validate() first; this returns only "".
//
// Replaces the file wholesale rather than merging: a skill is a short
// document, the caller has just composed the whole of it, and a partial
// update would leave a procedure half in one voice and half in another.
// Supporting files in the directory are left alone.
//
// The write is atomic — SKILL.md.tmp then rename — because the reader is
// every future session: a half-written procedure that still parses is
// the one failure mode nobody would catch.
//
// Returns the path written, or "" on failure.
std::string Save(const std::string& skillsDir, const std::string& name,
                 const std::string& description, const std::string& role,
                 const std::string& body);

// Ensure BFS indexes exist for the usage attributes so lifecycle
// queries are O(1). Safe to call on every launch.
void EnsureUsageIndexes();

} // namespace skills

#endif
