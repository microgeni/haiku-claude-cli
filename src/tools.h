#ifndef HAIKU_CLAUDE_CLI_TOOLS_H
#define HAIKU_CLAUDE_CLI_TOOLS_H

#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// Tool implementations exposed to Claude via the Messages API `tools`
// parameter. Each tool has a name, JSON schema for its input, and a
// handler that receives parsed input and returns a ToolResult.
namespace tools {

using json = nlohmann::json;

struct ToolResult {
	std::string content;
	bool        is_error = false;
};

// ── Per-session execution context ────────────────────────────────────────
// Tool execution used to be anchored to the process working directory,
// which made a per-session working directory impossible: two tabs with
// different workdirs would share one sandbox root. It was also wrong on
// its own terms — the GUI never chdir()s, so it told the model
// "Working directory: X" (config::ComposeSystem) while relative paths in
// Write/Edit/Glob resolved against wherever the app happened to be
// launched from.
//
// The context is installed by whoever drives a turn, on the thread that
// will run the tools (ChatSession's worker for the GUI, main() for the
// CLI), and is read by the tool handlers. It is thread-local, so two
// sessions running turns concurrently cannot see each other's.
// One entry of the TodoWrite/TodoRead checklist. Public so a session can
// own its own list (see Context::todos).
struct Todo {
	std::string content;
	std::string status;   // "pending", "in_progress", "completed"
};

struct Context {
	// Sandbox root, and the base that relative paths resolve against.
	// Empty means "use the process working directory" — which is what
	// the CLI wants, since it chdir()s into the project at startup.
	std::string workingDir;

	// The session's TodoWrite/TodoRead checklist. Null falls back to a
	// single process-wide list (the CLI's one conversation); with several
	// tabs each needs its own, or they overwrite each other's plans.
	// Must outlive the turn — ChatSession owns it.
	std::vector<Todo>* todos = nullptr;

	// Tools this turn may use, by name; empty = all. Set from the role's
	// allow-list (agents.h `tools:`) so a QA person is unable to Edit by
	// construction, not by request. Enforced twice: Definitions() omits
	// the rest so the model is never offered them, and Run() refuses them
	// if a call arrives anyway. WriteSkill is always allowed: it is
	// role-scoped by its own hook, not by this list.
	std::vector<std::string> allowedTools;
};

// True if `name` is usable under the calling thread's context. Matches
// case-insensitively so "bash" in a role file means Bash.
bool ToolAllowed(const std::string& name);

// ── Team hooks ──────────────────────────────────────────────────────────
// The Ask tool lets one team member put a request to another: the target
// runs a turn in their own session — their persona, model, sandbox and
// allow-list — and the reply comes back as this tool's result. Who exists
// and how a turn is run are GUI concerns (sessions live in tabs), so the
// core only knows a roster provider and a handler. With none installed —
// the CLI — the tool is not offered at all.
struct TeamMember {
	std::string name;   // the person, e.g. "Anna Lindqvist"
	std::string role;   // their job, e.g. "developer"
};
using RosterProvider = std::function<std::vector<TeamMember>()>;
using AskHandler     = std::function<ToolResult(const std::string& person,
                                                const std::string& request)>;
// Assign is Ask's non-blocking sibling: the request goes on the project
// board for the person and nobody waits. Same signature.
void SetTeamHooks(RosterProvider roster, AskHandler ask, AskHandler assign);
// StartTask with a `person`: hand the task to a colleague — someone by
// name, or a free person in a role — to do in their own conversation, in
// the background, collected with TaskStatus. A non-blocking Ask. Returns
// the tool result (the task id, or why not). GUI-only, like Ask.
using HandoverHandler = std::function<ToolResult(const std::string& person,
                                                 const std::string& label,
                                                 const std::string& request)>;
void SetHandoverHook(HandoverHandler handover);

// The current roster, or empty when no team hooks are installed.
std::vector<TeamMember> TeamRoster();

// The Report tool: a role files a written report for the project, which
// the Reports view lists. Separate from the team hooks because it is not
// addressed to anybody — and installed by the GUI for the same reason
// Assign is, since it needs the project directory and the writer's name.
// With none installed — the CLI — the tool is not offered at all.
using ReportHandler = std::function<ToolResult(const std::string& title,
                                               const std::string& markdown)>;
void SetReportHook(ReportHandler report);

// The Schedule tools: recurring work for the team (schedule.h).
//
// Two tools, deliberately, because the read-only allowlist is per tool
// and not per action. Listing a project's schedule is inspection and must
// stay plan-safe, so the tech lead can read it while planning; creating,
// editing or deleting a job changes what the project will go and do on
// its own, with nobody watching, and must never be trusted to run
// unsupervised. One tool with a `list` action would have had to be
// non-read-only as a whole, making the safe half unavailable in Plan Mode.
//
// Installed by the GUI for the same reason Assign and Report are: a job
// needs the project directory and the creator's name, and only a live
// session knows either. With none installed — the CLI — neither tool is
// offered.
using ScheduleLister  = std::function<ToolResult()>;
using ScheduleManager = std::function<ToolResult(const json& input)>;
void SetScheduleHooks(ScheduleLister list, ScheduleManager manage);

// The WriteSkill tool: a role records or corrects a procedure in its own
// skill library. Installed by the GUI for the same reason Report is — it
// needs the project directory and the caller's role, and only a live
// session knows either.
//
// Deliberately separate from the Write tool. The roles whose procedures
// are most worth keeping are the ones denied Write so they cannot touch
// source; this grants exactly the ability to write a SKILL.md and
// nothing else.
using SkillWriter = std::function<ToolResult(const std::string& name,
                                             const std::string& description,
                                             const std::string& body,
                                             bool shared)>;
void SetSkillHook(SkillWriter write);

// Installs a context for the calling thread for its lifetime, restoring
// the previous one on destruction (so nested turns / sub-agents nest).
class ScopedContext {
public:
	explicit ScopedContext(Context ctx);
	~ScopedContext();
	ScopedContext(const ScopedContext&)            = delete;
	ScopedContext& operator=(const ScopedContext&) = delete;

private:
	Context        fOwned;
	const Context* fPrev = nullptr;
};

// The calling thread's context. A default-constructed one when none is
// installed, which reproduces the historical process-cwd behaviour.
const Context& CurrentContext();

// The calling thread's sandbox root: CurrentContext().workingDir, or the
// process working directory when that is empty.
std::string RootDir();

// Resolve a tool-supplied path against RootDir(). Absolute paths are
// returned unchanged; relative paths are anchored to the root instead of
// to the process cwd.
std::string ResolvePath(const std::string& path);

// JSON array of tool Definitions to send as the request's `tools`
// parameter. Safe to call any number of times.
json Definitions();

// Dispatch a tool_use block by name with its parsed input. Unknown
// tool Names return an is_error result.
ToolResult Run(const std::string& name, const json& input);

// True when a tool must prompt the user for permission before its
// first execution in a session. Currently Bash, Write, and Edit.
//
// `input` is optional and lets a tool decide per-call: the Skill tool
// only prompts when the named skill's body contains a !`cmd` marker,
// since expanding it would execute shell that the user never typed.
// Callers that pass nothing get the conservative name-only answer.
bool RequiresPermission(const std::string& name,
                        const json& input = json::object());

// True when a tool cannot mutate the filesystem, shell, or any external
// state — safe to expose in Plan Mode. Read/Glob/Grep/WebFetch/WebSearch/
// Task/TodoRead/TodoWrite plus the Haiku read-only BFS tools (Query,
// ReadAttr). Bash, Write, Edit, WriteAttr, IndexAttr, and every MCP tool
// are treated as potentially mutating and excluded.
bool IsReadOnly(const std::string& name);

// Optional multi-line description of what the tool would do if the
// caller approves it. Shown between the `[tool: Name ...]` notice and
// the permission prompt. Empty for tools where the input dump is
// already self-explanatory (Bash, Read, Glob, Grep).
std::string Preview(const std::string& name, const json& input);

// A compact, single-line summary of a tool's most salient argument
// (the command for Bash, the path for Read/Write/Edit, the pattern for
// Grep/Glob, etc.). Newlines are collapsed to spaces. When maxLen > 0 the
// result is clamped to that many characters with a trailing ellipsis so it
// fits on one status row; pass maxLen == 0 to return the full, untruncated
// argument (used by the GUI tool log, which can show the whole command).
// Used by the CLI status line, the GUI tool log, and the Telegram bridge.
std::string ArgSummary(const std::string& name, const json& input,
                       size_t maxLen = 80);

// Structured diff for GUI display. Returns a header line followed by
// diff lines, each prefixed with '+' (addition), '-' (removal), or ' '
// (context). Lines are newline-terminated. Returns an empty string when
// the tool produces no diff (e.g. Bash) or when the diff cannot be built
// (file not found). Currently supports Edit and Write.
std::string GuiDiff(const std::string& name, const json& input);

// The 1-based line number an editor should jump to after a Write or Edit,
// computed from the same input the tool ran with. For Edit it is the line of
// the first replaced occurrence of old_string; for Write it is line 1 (top of
// the new/overwritten file). Returns 0 for tools with no meaningful position.
// Used to drive cursor placement when reopening edited files in the IDE.
int EditedLine(const std::string& name, const json& input);

} // namespace tools

#endif
