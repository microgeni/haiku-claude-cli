#ifndef HAIKU_CLAUDE_CLI_AGENTS_H
#define HAIKU_CLAUDE_CLI_AGENTS_H

#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// Subagents — Claude Code parity.
//
// A subagent is a Markdown file with YAML frontmatter followed by a
// system prompt. When the Task tool is invoked with a `subagent_type`
// matching one of these definitions, the agent loop runs the sub-turn
// with that definition's system prompt, model, and tool allow list
// instead of the generic defaults.
//
// Frontmatter fields:
//   name         Identifier used as subagent_type (defaults to filename).
//   description  When to delegate to this subagent — surfaced to the
//                model so it can choose the right one.
//   tools        Optional comma/space-separated allow list. When set,
//                only these tools are exposed to the subagent. Empty =
//                inherit all tools. (A subagent named with read-only
//                intent should list only read-only tools.) WriteSkill
//                is always available regardless: a role may record its
//                own skills, and only its own.
//   model        Optional model override (e.g. "haiku", "sonnet", or a
//                full model id). Empty = inherit the parent's model.
//   color        Optional UI hint, accepted and ignored for parity.
//
// Definitions load from the user dir (<ConfigDir>/agents) and the
// project dir (./.claude/agents). Project definitions override user
// ones of the same name.
namespace agents {

using json = nlohmann::json;

struct Agent {
	std::string name;          // subagent_type
	std::string description;   // delegation hint
	std::string prompt;        // markdown body → system prompt
	std::string tools;         // raw allow-list string ("" = all)
	std::string model;         // model override ("" = inherit)
	std::string color;         // UI hint (unused by the CLI)
	std::string title;         // job title for the GUI ("Developer"); "" = name
	// How often this role should be woken by the project timer, in
	// minutes. 0 = never, which is every role unless it says otherwise.
	// Written in the frontmatter as `schedule: 60m` / `2h` / `hourly`.
	//
	// A role with a schedule is one whose job is periodic rather than
	// reactive — writing a report, walking the board — and which would
	// otherwise never act, because an agent has no clock and only ever
	// runs when someone speaks to it.
	int schedule = 0;
	// Whether the user types to this role directly.
	//
	// The GUI hides the input pane for a role that does not take direct
	// input: those people receive work through delegation (Ask, Assign,
	// StartTask) from someone who does, and a prompt box on their tab
	// invites the user to bypass the very chain the team exists to form.
	//
	// Written in the frontmatter as `input: true`. False by default, so a
	// plain team member is read rather than typed at — a conversation with
	// no role at all (the ordinary Claude chat) is unaffected, since this
	// only applies where a role was found. The View ▸ Input toggle
	// (Cmd-I) remains the per-tab escape hatch.
	//
	// EXCEPTION: a role named "tech-lead" defaults to true (user decision
	// 2026-10-09). The tech lead is the team's doorway — the one member
	// the user is meant to talk to — and a team file that forgot the
	// `input:` line kept producing mute tech leads. An explicit
	// `input: false` in the file still wins, which is what
	// acceptsInputSet records.
	bool acceptsInput = false;
	// Whether the frontmatter said so, as opposed to the default.
	bool acceptsInputSet = false;
	std::string path;          // file it was loaded from; "" if not from disk
};

// An immutable snapshot of one project's roles: the user library plus
// that project's .claude/agents, merged. Immutable because Find() returns
// pointers into it that outlive the call — a snapshot is never mutated
// after it is published, only replaced.
class Registry {
public:
	Registry() = default;
	explicit Registry(std::vector<Agent> agents);

	const std::vector<Agent>& All() const { return fAgents; }
	const Agent* Find(const std::string& name) const;
	std::vector<std::string> Names() const;

	// A block describing available subagents for the system prompt so the
	// model can pass the right subagent_type to the Task tool. Empty when
	// no subagents are loaded.
	std::string SystemBlock() const;

private:
	std::vector<Agent> fAgents;
};

using RegistryPtr = std::shared_ptr<const Registry>;

// (Re)scan the user and project agent directories for one project and
// cache the result. Returns the new snapshot.
//
// This used to replace a single process-wide vector, which was wrong two
// ways once the GUI grew more than one project window: two windows with
// different .claude/agents each saw whichever loaded last, and — worse —
// Find() hands out raw pointers INTO that vector while a worker thread is
// using them. One window refreshing its tree could clear and reallocate
// the vector under another window's in-flight turn. Snapshots are
// immutable and reference-counted, so a pointer stays valid for as long as
// its caller holds the RegistryPtr it came from.
RegistryPtr Load(const std::string& userDir, const std::string& projectDir);

// The cached snapshot for a project, loading it on first use. `projectDir`
// is the project root; the user library is always included.
RegistryPtr ForProject(const std::string& projectDir);

// The registry this thread should resolve roles against: the one installed
// on this thread, else the process default, else an empty registry.
//
// A worker thread installs its session's registry for the duration of a
// turn, so api.cpp and config.cpp resolve correctly without being handed
// one. Anything that never installs one — the CLI throughout — gets the
// process default, unchanged.
RegistryPtr Current();

// Install `registry` for a scope, restoring the previous one on exit. For
// a thread that runs one turn: ChatSession's worker installs its session's
// registry so everything downstream — api.cpp resolving a subagent_type,
// config.cpp emitting SystemBlock() — resolves against the right project
// with no further plumbing. Mirrors api::ScopedCancelFlag.
//
// Deliberately no "install on this thread for good" call: a BWindow's
// constructor runs on the thread that CREATED the window, not on its
// looper thread, so such a call would reliably install onto the wrong
// thread. Window-thread code holds its RegistryPtr explicitly instead.
class ScopedRegistry {
public:
	explicit ScopedRegistry(RegistryPtr registry);
	~ScopedRegistry();
	ScopedRegistry(const ScopedRegistry&)            = delete;
	ScopedRegistry& operator=(const ScopedRegistry&) = delete;

private:
	RegistryPtr fPrev;
};

// The fallback for threads with nothing installed. Load() already sets
// it, so this is only needed to install a snapshot that did not come from
// a scan.
void SetProcessDefault(RegistryPtr registry);

// Write an agent definition to <dir>/<name>.md (frontmatter + prompt
// body), creating the directory. Does NOT reload the registry — call
// Load() after. Returns the path written, or "" on failure. Used by the
// GUI's Role dialog; the CLI only reads.
std::string Save(const Agent& agent, const std::string& dir);

// Remove a definition file. True on success or if already gone.
bool Delete(const std::string& path);

// ── Convenience wrappers over Current() ────────────────────────────────
// Unchanged signatures, so every existing call site keeps working; they
// now resolve against the calling thread's registry rather than a global.
// A caller that holds the returned Agent* across a suspension point
// should keep the RegistryPtr alive itself via Current().

// All loaded subagents, sorted by name.
const std::vector<Agent>& All();

// Sorted names (for listings / tab completion).
std::vector<std::string> Names();

// Look up by name; nullptr when absent.
const Agent* Find(const std::string& name);

// Resolve a frontmatter model alias ("haiku"/"sonnet"/"opus" or a full
// id) against the parent model. Returns `parentModel` unchanged when
// the agent has no override.
std::string ResolveModel(const Agent& a, const std::string& parentModel);

// Parse the `tools` allow list into a set of tool names. Empty result
// means "inherit all" (no filtering).
std::vector<std::string> ToolAllowList(const Agent& a);

// Parse an interval the way a role's `schedule:` frontmatter is parsed:
// "90" (bare minutes), "30m", "2h", "hourly", "daily", "off". Returns
// minutes, or 0 for never — including for anything it does not
// understand, because acting on a misread interval is worse than not
// acting. Floored at 1 minute (the tick's own resolution) and capped at
// a week. Shared with scheduled jobs so both read the same vocabulary.
int ParseSchedule(const std::string& raw);

// A block describing available subagents for the system prompt so the
// model can pass the right subagent_type to the Task tool. Empty when
// no subagents are loaded.
std::string SystemBlock();

} // namespace agents

#endif
