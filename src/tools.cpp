#include "tools.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <glob.h>
#include <map>
#include <poll.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

// Shared cancellation flag — set by Esc or Ctrl+C in main.cpp.
extern volatile sig_atomic_t g_interrupted;

#include <curl/curl.h>

#include "api.h"
#include "mcp.h"
#include "paths.h"
#include "skills.h"
#include "subagent.h"
#include "tui.h"

namespace tools {

// ── Per-session execution context ───────────────────────────────────────────
// Thread-local so two sessions running turns on their own worker threads
// cannot see each other's sandbox root. See tools.h for the rationale.
namespace {
thread_local const Context* tl_context = nullptr;
const Context kDefaultContext {};
}  // namespace

ScopedContext::ScopedContext(Context ctx)
	:
	// The context outlives the guard by living in the guard: callers build
	// one inline at the top of a turn and let it own the strings. fPrev is
	// initialised from the thread-local before the body repoints it, so
	// the previous context is still the one captured here.
	fOwned(std::move(ctx)),
	fPrev(tl_context)
{
	tl_context = &fOwned;
}

ScopedContext::~ScopedContext()
{
	tl_context = fPrev;
}

const Context& CurrentContext()
{
	return tl_context != nullptr ? *tl_context : kDefaultContext;
}

bool ToolAllowed(const std::string& name)
{
	const std::vector<std::string>& allowed = CurrentContext().allowedTools;
	if (allowed.empty()) return true;
	// WriteSkill is exempt from the role allow-list. A role's allow-list
	// exists to stop it touching the work (source, the thing under test);
	// recording its own procedure is not that, and the roles with the
	// tightest lists are exactly the ones whose skills were going unwritten.
	// The skill hook itself is the guard: it scopes the write to the
	// caller's role and refuses to overwrite another role's skill.
	if (name == "WriteSkill") return true;
	for (const std::string& a : allowed) {
		if (a.size() != name.size()) continue;
		bool same = true;
		for (size_t i = 0; i < a.size() && same; ++i)
			same = std::tolower(static_cast<unsigned char>(a[i]))
			    == std::tolower(static_cast<unsigned char>(name[i]));
		if (same) return true;
	}
	return false;
}

// ── Team hooks ──────────────────────────────────────────────────────────

namespace {
RosterProvider g_roster;
AskHandler     g_ask;
AskHandler     g_assign;
ReportHandler  g_report;
SkillWriter    g_skillWrite;
HandoverHandler g_handover;
ScheduleLister  g_scheduleList;
ScheduleManager g_scheduleManage;
}

void SetHandoverHook(HandoverHandler handover)
{
	g_handover = std::move(handover);
}

void SetTeamHooks(RosterProvider roster, AskHandler ask, AskHandler assign)
{
	g_roster = std::move(roster);
	g_ask    = std::move(ask);
	g_assign = std::move(assign);
}

void SetReportHook(ReportHandler report)
{
	g_report = std::move(report);
}

void SetScheduleHooks(ScheduleLister list, ScheduleManager manage)
{
	g_scheduleList   = std::move(list);
	g_scheduleManage = std::move(manage);
}

void SetSkillHook(SkillWriter write)
{
	g_skillWrite = std::move(write);
}

std::vector<TeamMember> TeamRoster()
{
	return g_roster ? g_roster() : std::vector<TeamMember>{};
}

namespace {

// The Ask tool's definition, with the current roster in its description
// so the model knows who it can talk to. Null when there is no team.
json ask_definition()
{
	if (!g_roster || !g_ask) return nullptr;
	const std::vector<TeamMember> roster = g_roster();
	if (roster.empty()) return nullptr;

	std::string who;
	for (const TeamMember& m : roster) {
		if (!who.empty()) who += "; ";
		who += m.name;
		if (!m.role.empty()) who += " (" + m.role + ")";
	}
	return {
		{"name", "Ask"},
		{"description",
			"Put a request to a colleague on this project's team. They answer "
			"in their own role, with their own memory of earlier conversations, "
			"and their reply is returned as this tool's result. Use it to "
			"delegate work that belongs to another role, or to get a second "
			"opinion. Address them by name, or by role to reach whoever holds "
			"it. Team: " + who + "."},
		{"input_schema", {
			{"type", "object"},
			{"properties", {
				{"person", {
					{"type", "string"},
					{"description", "Who to ask: a team member's name, or a role."}}},
				{"request", {
					{"type", "string"},
					{"description",
						"What you want from them, self-contained: they do not "
						"see this conversation."}}},
			}},
			{"required", json::array({"person", "request"})},
		}},
	};
}

ToolResult run_ask(const json& input)
{
	if (!g_ask) return {"error: there is no team in this process", true};
	const std::string person  = input.value("person",  std::string{});
	const std::string request = input.value("request", std::string{});
	if (person.empty() || request.empty())
		return {"error: Ask requires `person` and `request`", true};
	return g_ask(person, request);
}

json assign_definition()
{
	if (!g_roster || !g_assign) return nullptr;
	const std::vector<TeamMember> roster = g_roster();
	if (roster.empty()) return nullptr;
	std::string who;
	for (const TeamMember& m : roster) {
		if (!who.empty()) who += "; ";
		who += m.name;
		if (!m.role.empty()) who += " (" + m.role + ")";
	}
	return {
		{"name", "Assign"},
		{"description",
			"Put a task on the project board for a colleague. Unlike Ask, "
			"nobody waits: the task is queued, the user decides when it "
			"runs, and you will be told the result the next time you speak. "
			"Use it for work that can proceed without you, or that should "
			"run in parallel with what you are doing. Team: " + who + "."},
		{"input_schema", {
			{"type", "object"},
			{"properties", {
				{"person", {
					{"type", "string"},
					{"description", "Who it is for: a team member's name, or a role."}}},
				{"request", {
					{"type", "string"},
					{"description",
						"The task, self-contained: they do not see this "
						"conversation. Say what done looks like."}}},
			}},
			{"required", json::array({"person", "request"})},
		}},
	};
}

ToolResult run_assign(const json& input)
{
	if (!g_assign) return {"error: there is no board in this process", true};
	const std::string person  = input.value("person",  std::string{});
	const std::string request = input.value("request", std::string{});
	if (person.empty() || request.empty())
		return {"error: Assign requires `person` and `request`", true};
	return g_assign(person, request);
}

// ── StartTask / TaskStatus ──────────────────────────────────────────────
// StartTask is to Task what Assign is to Ask: the sub-agent is spawned and
// the parent turn carries straight on. Because nobody is blocked waiting
// for it, the result has to land somewhere retrievable — so StartTask
// hands back an id and TaskStatus collects it later. The registry and the
// worker thread live in subagent.{h,cpp}; see the header for why the
// spawn parameters are thread-local.
//
// Unlike Task, this cannot be implemented inline in the api.cpp agent
// loop: not blocking that loop is the entire point.
ToolResult run_start_task(const json& input)
{
	const std::string prompt = input.value("prompt", std::string{});
	if (prompt.empty())
		return {"error: StartTask requires a `prompt` argument", true};

	// Hand it over to a colleague instead of a sub-agent.
	const std::string person = input.value("person", std::string{});
	if (!person.empty()) {
		if (!input.value("subagent_type", std::string{}).empty())
			return {"error: give either `person` (a colleague does it) or "
			        "`subagent_type` (a read-only sub-agent does it), not both",
			        true};
		if (!g_handover)
			return {"error: there is no team in this process, so a task "
			        "cannot be handed to a person here. Omit `person` for a "
			        "sub-agent.", true};
		return g_handover(person, input.value("description", std::string{}),
		                  prompt);
	}

	std::string error;
	const std::string id = subagent::Start(
		input.value("description",   std::string{}),
		prompt,
		input.value("subagent_type", std::string{}),
		&error);
	if (id.empty())
		return {"error: " + error, true};

	return {"Started " + id + ". It runs in the background; the parent turn "
	        "is not blocked. Collect the result with TaskStatus(id=\"" + id
	        + "\") — do not poll in a tight loop, do other useful work first. "
	          "Results stay retrievable, so reading one does not consume it.",
	        false};
}

std::string describe_task(const subagent::Status& s)
{
	std::string out = s.id + "  [";
	switch (s.state) {
		case subagent::State::Running: out += "running"; break;
		case subagent::State::Done:    out += "done";    break;
		case subagent::State::Failed:  out += "failed";  break;
	}
	out += "]  " + s.label;
	char secs[32];
	snprintf(secs, sizeof(secs), "%.1fs", s.elapsed_seconds);
	out += "  (" + std::string(secs) + ")";
	return out;
}

ToolResult run_task_status(const json& input)
{
	const std::string id = input.value("id", std::string{});

	// No id: list everything, so a caller that lost an id can recover it
	// rather than being told "unknown".
	if (id.empty()) {
		const std::vector<subagent::Status> all = subagent::List();
		if (all.empty())
			return {"No background tasks have been started in this session.", false};
		std::string out = "Background tasks:\n";
		for (const auto& s : all) out += "  " + describe_task(s) + "\n";
		out += "\nPass `id` to read one task's result.";
		return {out, false};
	}

	const subagent::Status s = subagent::Get(id);
	if (!s.known) {
		return {"error: no such task `" + id + "`. Call TaskStatus with no "
		        "arguments to list the tasks this session started.", true};
	}

	std::string out = describe_task(s) + "\n";
	// The card this task is recorded on, so an id leads to its card as the
	// card's claude:task_id leads back to the id.
	if (!s.card.empty()) out += "card: " + s.card + "\n";
	if (s.state == subagent::State::Running) {
		out += "\nStill running. Do something else and check again later.";
		return {out, false};
	}
	if (s.input_tokens > 0 || s.output_tokens > 0) {
		out += "tokens: " + std::to_string(s.input_tokens) + " in, "
		     + std::to_string(s.output_tokens) + " out\n";
	}
	out += "\n" + s.result;
	// A failed sub-agent is reported as a normal result, not a tool error:
	// the failure is the answer to "how did it go", and flagging it as an
	// error would suggest TaskStatus itself went wrong.
	return {out, false};
}

json report_definition()
{
	if (!g_report) return nullptr;
	return {
		{"name", "Report"},
		{"description",
			"File a written report for this project. It is saved as a "
			"Markdown file and appears under Views \xE2\x96\xB8 Reports, "
			"newest first, where the user reads it later without replaying "
			"the conversation. A report is addressed to nobody and closes "
			"nothing \xE2\x80\x94 use Assign for work that needs doing. "
			"Write the body as you would a short note to a colleague "
			"arriving cold: what happened, what it means, what is open."},
		{"input_schema", {
			{"type", "object"},
			{"properties", {
				{"title", {
					{"type", "string"},
					{"description",
						"One line naming the report — the SUBJECT, with "
						"no date or time in it: the reports view shows when "
						"it was filed in a column of its own, so a dated "
						"title says everything twice. Optional: the first "
						"heading of the body is used when this is absent."}}},
				{"markdown", {
					{"type", "string"},
					{"description",
						"The report itself, as Markdown. Headings, lists and "
						"tables all render."}}},
			}},
			{"required", json::array({"markdown"})},
		}},
	};
}

ToolResult run_report(const json& input)
{
	if (!g_report) return {"error: there is no project to report to", true};
	const std::string title    = input.value("title",    std::string{});
	const std::string markdown = input.value("markdown", std::string{});
	if (markdown.empty()) return {"error: Report requires `markdown`", true};
	return g_report(title, markdown);
}


// ── Schedule: recurring work for the team ───────────────────────────────
// Two tools over one model, split along the read-only line. See
// tools.h SetScheduleHooks for why the split is not cosmetic.

json schedule_list_definition()
{
	if (!g_scheduleList) return nullptr;
	return {
		{"name", "ScheduleList"},
		{"description",
			"List this project's scheduled jobs: recurring work that runs "
			"on its own, with nobody present. Shows each job's title, who "
			"it is for, how often it runs, when it next runs, and how its "
			"last run ended. Read this before proposing a schedule change "
			"\xE2\x80\x94 a job that already exists does not need creating, "
			"and two jobs doing the same work on different clocks is a mess "
			"to unpick. Takes no arguments."},
		{"input_schema", {
			{"type", "object"},
			{"properties", json::object()},
		}},
	};
}

ToolResult run_schedule_list()
{
	if (!g_scheduleList)
		return {"error: there is no project schedule in this process", true};
	return g_scheduleList();
}

json schedule_definition()
{
	if (!g_scheduleManage) return nullptr;
	std::string who;
	if (g_roster) {
		for (const TeamMember& m : g_roster()) {
			if (!who.empty()) who += "; ";
			who += m.name;
			if (!m.role.empty()) who += " (" + m.role + ")";
		}
	}
	return {
		{"name", "Schedule"},
		{"description",
			"Manage this project's scheduled jobs \xE2\x80\x94 recurring "
			"work that runs itself on an interval, with nobody watching. "
			"Use it for work that is genuinely periodic: a daily summary, "
			"an hourly board sweep. Do not use it to run something once "
			"\xE2\x80\x94 that is Ask (now) or Assign (when the user is "
			"ready).\n\n"
			"A scheduled job acts on its own and keeps acting, so create "
			"one deliberately: call ScheduleList first to see what already "
			"runs, give the job a prompt that is self-contained (its "
			"assignee sees no conversation, not even this one), and prefer "
			"the longest interval that still does the job."
			+ (who.empty() ? std::string()
			               : "\n\nTeam: " + who + ".")},
		{"input_schema", {
			{"type", "object"},
			{"properties", {
				{"action", {
					{"type", "string"},
					{"enum", json::array({"create", "update", "enable",
					                      "disable", "delete", "run_now"})},
					{"description",
						"What to do. `create` needs title, prompt, person "
						"and every; the rest need `title` to name an "
						"existing job. `run_now` runs it once immediately "
						"without altering its schedule."}}},
				{"title", {
					{"type", "string"},
					{"description",
						"The job's short label. For `create` this names the "
						"new job; for every other action it identifies the "
						"existing one to act on."}}},
				{"prompt", {
					{"type", "string"},
					{"description",
						"What the assignee is asked to do, each time it "
						"runs. Self-contained: they see no conversation and "
						"have no memory of previous runs, so say what to "
						"look at and what done looks like. Required for "
						"`create`; with `update` it replaces the prompt."}}},
				{"person", {
					{"type", "string"},
					{"description",
						"Who runs it: a team member's name, or a role. "
						"Required for `create`."}}},
				{"every", {
					{"type", "string"},
					{"description",
						"How often: \"30m\", \"2h\", \"daily\", \"2d\", "
						"\"weekly\". Minimum one minute, maximum one week. "
						"Required for `create`."}}},
				{"at", {
					{"type", "string"},
					{"description",
						"Optional. The time of day the job runs, as "
						"\"HH:MM\" local time — \"daily\" with `at` "
						"\"09:00\" means every day at nine, not every 24 "
						"hours from whenever it last ran. Prefer it for "
						"anything a human reads at a particular time, "
						"because without it a missed or deferred run pushes "
						"every later run later. Only valid with an interval "
						"of whole days (\"daily\", \"2d\", \"weekly\"). "
						"With `update`, pass \"none\" to remove it."}}},
				{"new_title", {
					{"type", "string"},
					{"description",
						"With `update`, rename the job to this."}}},
				{"quiet_from", {
					{"type", "string"},
					{"description",
						"Optional. Start of a daily window during which the "
						"job must NOT run, as \"HH:MM\" local time — e.g. "
						"\"02:00\" to leave the small hours alone. Needs "
						"`quiet_to` as well. A run falling inside the window "
						"is deferred to the end of it, not skipped. With "
						"`update`, pass \"none\" to remove the window."}}},
				{"quiet_to", {
					{"type", "string"},
					{"description",
						"Optional. End of the quiet window, as \"HH:MM\". "
						"The window may cross midnight (\"22:00\" to "
						"\"06:00\")."}}},
			}},
			{"required", json::array({"action"})},
		}},
	};
}

ToolResult run_schedule(const json& input)
{
	if (!g_scheduleManage)
		return {"error: there is no project schedule in this process", true};
	const std::string action = input.value("action", std::string{});
	if (action.empty())
		return {"error: Schedule requires `action`", true};
	return g_scheduleManage(input);
}

json write_skill_definition()
{
	if (!g_skillWrite) return nullptr;
	return {
		{"name", "WriteSkill"},
		{"description",
			"Record or correct a skill \xE2\x80\x94 a written procedure the "
			"next person follows \xE2\x80\x94 in this project's skill "
			"library. Use it when you have finished something non-trivial "
			"that will be done again, and when you followed a skill that "
			"turned out to be wrong, stale or missing a step: fix it and "
			"say you did. Writing an existing skill replaces its body, so "
			"pass the whole corrected procedure, not just the change. "
			"By default the skill belongs to your role and only your role "
			"sees it; you cannot overwrite another role's skill. Only "
			"write a procedure you have actually run to completion \xE2\x80\x94 "
			"one describing what ought to work is worse than none, because "
			"it will be followed."},
		{"input_schema", {
			{"type", "object"},
			{"properties", {
				{"name", {
					{"type", "string"},
					{"description",
						"Skill name: lower-case words joined by hyphens. "
						"Becomes the directory and the /slash-command."}}},
				{"description", {
					{"type", "string"},
					{"description",
						"One line, about 60 characters, saying WHEN to reach "
						"for this. It is loaded into every future session, so "
						"keep it short and make it a trigger, not a summary."}}},
				{"body", {
					{"type", "string"},
					{"description",
						"The procedure as Markdown: the steps in order, with "
						"the real commands, what each one proves, and what a "
						"failure looks like. Written without frontmatter \xE2\x80\x94 "
						"that is added for you."}}},
				{"shared", {
					{"type", "boolean"},
					{"description",
						"True to make it visible to every role instead of "
						"only yours. Use only for a procedure everyone "
						"genuinely needs; the default is your role alone."}}},
			}},
			{"required", json::array({"name", "description", "body"})},
		}},
	};
}

ToolResult run_write_skill(const json& input)
{
	if (!g_skillWrite)
		return {"error: there is no project skill library in this process", true};
	const std::string name = input.value("name",        std::string{});
	const std::string desc = input.value("description", std::string{});
	const std::string body = input.value("body",        std::string{});
	const bool       shared = input.value("shared",     false);
	if (name.empty() || desc.empty() || body.empty())
		return {"error: WriteSkill requires `name`, `description` and `body`",
		        true};
	return g_skillWrite(name, desc, body, shared);
}

} // namespace

// The sandbox root for this thread. Falls back to the process working
// directory, which is what the CLI wants (it chdir()s into the project).
// Never returns a trailing slash, so prefix comparisons in
// path_inside_root() are exact.
std::string RootDir()
{
	std::string root = CurrentContext().workingDir;
	if (root.empty()) {
		char buf[4096];
		if (!getcwd(buf, sizeof(buf))) return std::string();
		root = buf;
	}
	while (root.size() > 1 && root.back() == '/')
		root.pop_back();
	return root;
}

// Anchor a tool-supplied path to the sandbox root. Absolute paths are
// returned as-is (path_inside_root then decides whether they are allowed);
// relative paths resolve against the root rather than the process cwd,
// which is the whole point of a per-session working directory.
std::string ResolvePath(const std::string& path)
{
	if (path.empty() || path[0] == '/') return path;
	const std::string root = RootDir();
	if (root.empty()) return path;
	return root + "/" + path;
}

namespace {

// ── Large tool output: spill to disk instead of discarding ──────────
//
// Hard truncation loses data the model may need and gives it no way to
// recover: if the answer sits past the cap, it is simply gone and the
// model cannot tell what it missed. Instead, write the full output to a
// file and hand back a head+tail preview plus the path, so the model can
// Read the remainder (with start_line/end_line) when the preview isn't
// enough.
//
// Keeping both ends matters: the head carries the command's first output
// and the tail usually carries the summary line or error that says how it
// finished. A middle-only cut would drop whichever the model needed.
constexpr size_t kMaxInlineBytes  = 32 * 1024;
constexpr size_t kPreviewHeadBytes = 12 * 1024;
constexpr size_t kPreviewTailBytes = 4 * 1024;

// Directory for spilled results. Under /tmp on Haiku (and everywhere
// else), so results are cleaned up on reboot and never pollute the
// user's project tree.
std::string SpillDir() {
	return "/tmp/claude-results";
}

// Write `output` to a uniquely-named file and return its path, or an
// empty string if the spill failed for any reason (read-only /tmp, disk
// full). Callers fall back to plain truncation when this returns empty:
// a failed spill must never fail the tool call itself.
std::string SpillToFile(const std::string& tool, const std::string& output) {
	const std::string dir = SpillDir();
	if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return {};

	// Name by tool + pid + a monotonic counter so concurrent tool calls
	// in the same process cannot collide.
	static int counter = 0;
	const std::string path = dir + "/" + tool + "-"
		+ std::to_string(static_cast<long>(getpid())) + "-"
		+ std::to_string(++counter) + ".txt";

	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	if (!f.is_open()) return {};
	f.write(output.data(), static_cast<std::streamsize>(output.size()));
	if (!f.good()) return {};
	f.close();
	return path;
}

// Cap a tool's output for inclusion in the conversation. Outputs at or
// under the inline limit pass through untouched. Larger ones are spilled
// to disk and replaced by a head+tail preview annotated with the full
// byte count and the path to the complete output.
//
// `output` is taken BY VALUE deliberately: every caller hands over a
// std::move'd buffer, so it is move-constructed rather than copied, and
// the small-output path returns it by move. A const reference would turn
// each call into a copy of what can be megabytes of tool output.
// cppcheck-suppress passedByValue
std::string CapOutput(const std::string& tool, std::string output) {
	if (output.size() <= kMaxInlineBytes) return output;

	const size_t total = output.size();
	const std::string path = SpillToFile(tool, output);

	std::string preview = output.substr(0, kPreviewHeadBytes);
	preview += "\n\n[... ";
	preview += std::to_string(total - kPreviewHeadBytes - kPreviewTailBytes);
	preview += " bytes omitted ...]\n\n";
	preview += output.substr(total - kPreviewTailBytes);

	if (path.empty()) {
		// Spill failed — degrade to the old behaviour rather than error.
		preview += "\n[output truncated: " + std::to_string(total)
				 + " bytes total, could not be saved to disk]";
	} else {
		preview += "\n[full output (" + std::to_string(total) + " bytes) saved to "
				 + path + " — use Read on that path, with start_line/end_line "
				 "or Grep, to see the omitted portion]";
	}
	return preview;
}

ToolResult run_read(const json& input) {
	const std::string rawPath = input.value("path", std::string{});
	if (rawPath.empty()) {
		return {"error: Read requires a `path` argument", true};
	}
	// Relative paths resolve against the session's working directory, not
	// the process cwd.
	const std::string path = ResolvePath(rawPath);

	std::ifstream f(path);
	if (!f.is_open()) {
		return {"error: cannot open " + path, true};
	}

	// Guard against the model sending start_line/end_line as a string
	// or null instead of an integer — json::value<int>() segfaults
	// (via from_json) when the stored type isn't a JSON number.
	const int start = (input.contains("start_line") && input["start_line"].is_number())
	                ? input["start_line"].get<int>() : 0;
	const int end   = (input.contains("end_line")   && input["end_line"].is_number())
	                ? input["end_line"].get<int>()   : 0;

	std::ostringstream out;
	std::string        line;
	int                ln = 0;
	bool               first = true;
	while (std::getline(f, line)) {
		++ln;
		if (start > 0 && ln < start) continue;
		if (end   > 0 && ln > end)   break;
		if (!first) out << '\n';
		out << line;
		first = false;
	}

	if (first) {
		return {"(empty or out-of-range read at " + path + ")", false};
	}
	return {out.str(), false};
}

// True when `path` lands inside the calling thread's sandbox root. Relative
// paths are resolved against that root first, so they are inside it by
// construction — which is only true now that ResolvePath anchors them there
// rather than leaving them to the process cwd.
bool path_inside_root(const std::string& path) {
	if (path.empty()) return false;
	const std::string root = RootDir();
	if (root.empty()) return false;
	const std::string full = ResolvePath(path);
	if (full.compare(0, root.size(), root) != 0) return false;
	// Prefix match alone would let "/rootevil" pass for root "/root".
	return full.size() == root.size() || full[root.size()] == '/';
}

ToolResult run_write(const json& input) {
	const std::string path = ResolvePath(input.value("path", std::string{}));
	if (path.empty()) {
		return {"error: Write requires a `path` argument", true};
	}
	if (!input.contains("content")) {
		return {"error: Write requires a `content` argument", true};
	}
	const std::string content = input.value("content", std::string{});

	if (!paths::EnsureParentDir(path)) {
		return {"error: cannot create parent directory for " + path, true};
	}

	std::ofstream f(path, std::ios::binary);
	if (!f.is_open()) {
		return {"error: cannot open " + path + " for writing", true};
	}
	f.write(content.data(), static_cast<std::streamsize>(content.size()));
	f.close();
	if (!f) {
		return {"error: write to " + path + " failed", true};
	}

	return {"wrote " + std::to_string(content.size()) + " bytes to " + path, false};
}

// Build a dashed rule U+254C ╌ repeated to `width` display columns.
// Matches Claude Code's ╌╌╌ separator style exactly.
static std::string make_dash_rule(int width) {
	std::string rule;
	rule.reserve(static_cast<size_t>(width) * 3);
	for (int i = 0; i < width; ++i) rule += "\xE2\x95\x8C"; // U+254C ╌
	return rule;
}

// Build a Claude Code-style permission preview block:
//
//   [tool label line]
//   [filename line]
//   [optional warning line]
//   ╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌
//    1  line one
//    2  line two
//   ...
//   ╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌╌
//
// label:   tool label, e.g. "Create file" or "Edit file"
// path:    file path shown on its own line below the label
// warning: optional third header line (outside-cwd note etc.)
// content: text to display inside the rules
// lang:    language tag for syntax highlighting
// changed_lines: set of 1-based line numbers to mark as changed;
//                empty = all lines are context (Write preview)
// old_lines: set of 1-based line numbers that are removals (shown red -)
// new_lines: set of 1-based line numbers that are additions (shown green +)
struct DiffMark { bool is_add; bool is_remove; };
static std::string make_preview_block(
		const std::string& label,
		const std::string& path,
		const std::string& warning,
		const std::string& content,
		const std::string& lang,
		const std::map<int,DiffMark>& diff_marks = {}) {

	constexpr int kMaxLines = 50; // show up to 50 lines of context

	// Rule width = terminal width, capped at 96, min 40.
	const int tw       = tui::TerminalWidth();
	const int rule_w   = std::max(40, std::min(96, tw > 0 ? tw : 80));
	const std::string rule = tui::Dim(make_dash_rule(rule_w));

	// Count total lines.
	const size_t nlines = std::count(content.begin(), content.end(), '\n')
	                    + (content.empty() || content.back() == '\n' ? 0 : 1);

	std::ostringstream body;

	// Header: label on its own line, then path, then optional warning.
	body << " " << tui::Bold(label) << "\n";
	body << " " << path << "\n";
	if (!warning.empty()) {
		body << " " << tui::Yellow(warning) << "\n";
	}
	body << rule << "\n";

	size_t lines_shown = 0;
	int    ln           = 1;
	std::string line;
	std::istringstream iss(content);
	while (lines_shown < kMaxLines && std::getline(iss, line)) {
		char num[8];
		std::snprintf(num, sizeof(num), "%2d", ln);

		auto it = diff_marks.find(ln);
		if (it != diff_marks.end()) {
			if (it->second.is_remove) {
				// Marker: line number + " - ", content: syntax-highlighted.
				// DiffRemoved renders with a dark-red background; the content
				// gets the near-white fg so it stays readable, but we still
				// apply syntax highlighting so type / keyword colours show.
				const std::string marker      = std::string(num) + " - ";
				const std::string highlighted = tui::HighlightCode(lang, line);
				body << tui::DiffRemoved(marker, highlighted) << "\n";
			} else {
				// Marker: line number + " + ", content: syntax-highlighted.
				const std::string marker      = std::string(num) + " + ";
				const std::string highlighted = tui::HighlightCode(lang, line);
				body << tui::DiffAdded(marker, highlighted) << "\n";
			}
		} else {
			// Unchanged context line: dim number, space, plain content.
			body << tui::Dim(std::string(num)) << "   "
			     << tui::HighlightCode(lang, line) << "\n";
		}
		++lines_shown;
		++ln;
	}

	const size_t remaining = nlines > lines_shown ? nlines - lines_shown : 0;
	if (remaining > 0) {
		body << tui::Dim("     ... (" + std::to_string(remaining) + " more lines)") << "\n";
	}
	body << rule;
	return body.str();
}

// Preview for the Skill tool: show which shell commands the skill body
// will execute, since that is the only reason this tool ever prompts.
std::string preview_skill(const json& input) {
	const std::string name = input.value("name", std::string{});
	const std::optional<skills::Skill> s = skills::Find(name);
	if (!s) return {};

	std::string out = "skill: " + name + "\n";
	if (!s->description.empty()) out += s->description + "\n";
	out += "\nExpanding this skill runs the following shell command(s):\n";
	// Same scan as skills::inject_dynamic_context.
	const std::string& b = s->body;
	for (size_t i = 0; i + 1 < b.size(); ++i) {
		if (b[i] != '!' || b[i + 1] != '`') continue;
		const size_t close = b.find('`', i + 2);
		if (close == std::string::npos) break;
		out += "  $ " + b.substr(i + 2, close - (i + 2)) + "\n";
		i = close;
	}
	return out;
}

// Extract the directory component of a path for the "allow all in <dir>/"
// session option. Returns the immediate parent directory name, e.g.
// "src/foo.cpp" → "src/", "/tmp/bar.cpp" → "tmp/".
// Falls back to empty string (→ session-wide) when the path has no dir.
std::string preview_write(const json& input) {
	const std::string path    = input.value("path", std::string{});
	const std::string content = input.value("content", std::string{});
	const size_t      nlines  = std::count(content.begin(), content.end(), '\n')
	                          + (content.empty() || content.back() == '\n' ? 0 : 1);

	std::string label;
	std::string warning;
	std::ifstream existing(path);
	if (existing.is_open()) {
		existing.seekg(0, std::ios::end);
		const auto old_size = static_cast<long>(existing.tellg());
		label = "Overwrite file  (" + std::to_string(old_size) + " \xE2\x86\x92 "
		      + std::to_string(content.size()) + " bytes, "
		      + std::to_string(nlines) + " lines)";
	} else {
		label = "Create file  (" + std::to_string(content.size()) + " bytes, "
		      + std::to_string(nlines) + " lines)";
	}
	if (!path_inside_root(path)) {
		warning = "This will write outside the working directory";
	}

	// Write preview: no diff marks — all lines are plain context.
	return make_preview_block(label, path, warning, content,
	                          tui::LangFromPath(path), {});
}

std::string read_file_all(const std::string& path) {
	std::ifstream f(path, std::ios::binary);
	if (!f.is_open()) return {};
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

size_t count_occurrences(const std::string& haystack, const std::string& needle) {
	if (needle.empty()) return 0;
	size_t count = 0;
	size_t pos   = 0;
	while ((pos = haystack.find(needle, pos)) != std::string::npos) {
		++count;
		pos += needle.size();
	}
	return count;
}

ToolResult run_edit(const json& input) {
	const std::string path  = ResolvePath(input.value("path",       std::string{}));
	const std::string old_s = input.value("old_string", std::string{});
	const std::string new_s = input.value("new_string", std::string{});
	const bool replace_all  = input.value("replace_all", false);

	if (path.empty())  return {"error: Edit requires a `path` argument", true};
	if (old_s.empty()) return {"error: Edit requires a non-empty `old_string`", true};

	std::string content = read_file_all(path);
	if (content.empty()) {
		std::ifstream test(path);
		if (!test.is_open()) return {"error: cannot open " + path, true};
	}

	const size_t count = count_occurrences(content, old_s);
	if (count == 0) {
		return {"error: old_string not found in " + path, true};
	}
	if (count > 1 && !replace_all) {
		return {"error: old_string matches " + std::to_string(count)
				+ " times in " + path + "; set replace_all=true to replace all", true};
	}

	std::string out;
	out.reserve(content.size());
	size_t start = 0;
	size_t match;
	while ((match = content.find(old_s, start)) != std::string::npos) {
		out.append(content, start, match - start);
		out.append(new_s);
		start = match + old_s.size();
		if (!replace_all) break;
	}
	out.append(content, start, std::string::npos);

	std::ofstream of(path, std::ios::binary);
	if (!of.is_open()) return {"error: cannot open " + path + " for writing", true};
	of.write(out.data(), static_cast<std::streamsize>(out.size()));
	of.close();
	if (!of) return {"error: write to " + path + " failed", true};

	const std::string plural = (count == 1) ? "" : "s";
	return {"edited " + path + " (" + std::to_string(count) + " replacement" + plural + ")", false};
}

std::string preview_edit(const json& input) {
	const std::string path  = input.value("path",       std::string{});
	const std::string old_s = input.value("old_string", std::string{});
	const std::string new_s = input.value("new_string", std::string{});
	const bool replace_all  = input.value("replace_all", false);

	const std::string content = read_file_all(path);
	if (content.empty() && !std::ifstream(path).is_open()) {
		return " Edit file\n " + path + "\n [error: cannot open]";
	}

	const size_t count = count_occurrences(content, old_s);
	if (count == 0) {
		return " Edit file\n " + path + "\n [error: old_string not found]";
	}
	if (count > 1 && !replace_all) {
		return " Edit file\n " + path + "\n [error: " + std::to_string(count)
		     + " matches; set replace_all=true]";
	}

	// Find the first match to determine which lines are affected.
	const size_t match_pos = content.find(old_s);
	int old_start_ln = 1;
	for (size_t i = 0; i < match_pos; ++i)
		if (content[i] == '\n') ++old_start_ln;

	// Count how many lines the old string spans.
	const int old_nlines = static_cast<int>(
		std::count(old_s.begin(), old_s.end(), '\n')) + 1;
	// Count lines in the new string.
	const int new_nlines = static_cast<int>(
		std::count(new_s.begin(), new_s.end(), '\n')) + 1;

	// Build the "after" content: replace old_s with new_s once.
	const size_t after_pos   = match_pos;
	std::string after_content;
	after_content.reserve(content.size() - old_s.size() + new_s.size());
	after_content.append(content, 0, after_pos);
	after_content += new_s;
	after_content.append(content, after_pos + old_s.size(), std::string::npos);

	// Produce unified diff view: full file with the changed lines
	// substituted and marked. We show the "after" content in full
	// (matching Claude Code's style) with diff markers on changed lines.
	// Build diff_marks: lines [old_start_ln .. old_start_ln + old_nlines - 1]
	// become removals, replaced by [old_start_ln .. old_start_ln + new_nlines - 1]
	// as additions in the after view.
	std::map<int,DiffMark> marks;
	for (int i = 0; i < new_nlines; ++i) {
		// In the after_content these are additions.
		marks[old_start_ln + i] = {true, false};
	}
	// The removed lines no longer appear in after_content, so we need a
	// separate removal block. Strategy: prepend old lines before the new
	// lines in a virtual view. Build a combined display: prefix (unchanged)
	// + removed lines (old) + added lines (new) + suffix (unchanged).

	// Simpler approach matching Claude Code exactly: show the full file
	// after the edit, with changed lines marked as additions, plus the
	// removed lines inserted just before them marked as removals — same
	// line number repeated like Claude Code does (4 - / 4 +).
	// Build display_content = prefix_lines + removal_lines + addition_lines + suffix_lines
	std::vector<std::string> before_lines, old_lines_v, new_lines_v, after_lines;
	{
		std::istringstream iss(content);
		std::string l;
		int ln = 1;
		while (std::getline(iss, l)) {
			if (ln < old_start_ln)
				before_lines.push_back(l);
			else if (ln < old_start_ln + old_nlines)
				old_lines_v.push_back(l);
			else
				after_lines.push_back(l);
			++ln;
		}
	}
	{
		std::istringstream iss(new_s);
		std::string l;
		while (std::getline(iss, l)) new_lines_v.push_back(l);
		if (!new_s.empty() && new_s.back() != '\n' && new_lines_v.empty())
			new_lines_v.push_back(new_s);
	}

	// Reassemble display string and marks map together.
	std::string display;
	std::map<int,DiffMark> diff_marks;
	int dln = 1;
	for (const auto& l : before_lines) {
		display += l; display += '\n'; ++dln;
	}
	const int removal_start = dln;
	for (const auto& l : old_lines_v) {
		display += l; display += '\n';
		diff_marks[dln++] = {false, true}; // removal
	}
	for (const auto& l : new_lines_v) {
		display += l; display += '\n';
		diff_marks[dln++] = {true, false}; // addition
	}
	for (const auto& l : after_lines) {
		display += l; display += '\n'; ++dln;
	}
	(void)removal_start;

	// Warning for outside-cwd edits.
	std::string warning;
	if (!path_inside_root(path)) {
		warning = "This will modify outside the working directory";
	}
	if (count > 1) {
		if (!warning.empty()) warning += " \xC2\xB7 ";
		warning += std::to_string(count) + " occurrences (replace_all)";
	}

	return make_preview_block("Edit file", path, warning, display,
	                          tui::LangFromPath(path), diff_marks);
}

size_t append_to_string(void* ptr, size_t size, size_t nmemb, void* userp) {
	auto* out = static_cast<std::string*>(userp);
	out->append(static_cast<char*>(ptr), size * nmemb);
	return size * nmemb;
}

// struct Todo now lives in tools.h so a session can own its own list.

// Fallback list used when no session context is installed — i.e. the CLI,
// which has exactly one conversation.
std::vector<Todo> g_todos;

// The checklist the calling thread should read and write: the session's own
// when a context is installed, else the process-wide one.
std::vector<Todo>& todo_store() {
	std::vector<Todo>* const owned = CurrentContext().todos;
	return owned != nullptr ? *owned : g_todos;
}

std::string format_todos() {
	const std::vector<Todo>& todos = todo_store();
	if (todos.empty()) return "(no todos)";
	std::ostringstream out;
	for (size_t i = 0; i < todos.size(); ++i) {
		const char* mark = "[ ]";
		if (todos[i].status == "completed")        mark = "[x]";
		else if (todos[i].status == "in_progress") mark = "[-]";
		if (i > 0) out << "\n";
		out << mark << " " << todos[i].content;
	}
	return out.str();
}

ToolResult run_todowrite(const json& input) {
	if (!input.contains("todos") || !input["todos"].is_array()) {
		return {"error: TodoWrite requires a `todos` array", true};
	}
	std::vector<Todo>& todos = todo_store();
	todos.clear();
	for (const auto& t : input["todos"]) {
		if (!t.is_object()) continue;
		Todo todo;
		todo.content = t.value("content", std::string{});
		todo.status  = t.value("status",  std::string{"pending"});
		if (todo.content.empty()) continue;
		todos.push_back(std::move(todo));
	}
	return {"updated todo list (" + std::to_string(todos.size()) + " items)\n"
			+ format_todos(), false};
}

ToolResult run_todoread(const json& /*input*/) {
	return {format_todos(), false};
}

// Skill — load a skill's full instructions on demand.
//
// The system prompt advertises only each skill's name and (<=60 char)
// description, because that index is carried on every request. Acting on
// the description alone means guessing at the procedure, so this tool
// hands back the real SKILL.md body when the model decides a skill fits.
//
// Expansion is identical to the `/skill-name` path — skills::Expand runs
// {{args}} substitution and !`cmd` dynamic-context injection — so a skill
// behaves the same whether the user invoked it or the model did. Expand()
// also records the use, which is what makes autonomous invocations show up
// in the BFS usage telemetry.
ToolResult run_skill(const json& input) {
	const std::string name = input.value("name", std::string{});
	if (name.empty()) {
		return {"error: Skill requires a `name` argument", true};
	}
	const std::string args = input.value("args", std::string{});

	// In plan mode the model must be able to read a procedure, but the
	// act of reading it must not execute anything — so !`cmd` markers are
	// reported rather than run. This is what lets Skill stay in the
	// read-only toolset (see IsReadOnly).
	const bool planMode = api::PlanModeActive();

	bool found = false;
	std::string body = skills::Expand(name, args, found, /*runShell=*/!planMode);
	if (!found) {
		// List what does exist so a near-miss name self-corrects in one
		// turn instead of the model retrying blind.
		std::string known;
		for (const auto& s : skills::All()) {
			if (!known.empty()) known += ", ";
			known += s.name;
		}
		return {"error: no skill named '" + name + "'"
				+ (known.empty() ? std::string(" (no skills are installed)")
								 : " — available skills: " + known), true};
	}
	if (body.empty()) {
		return {"error: skill '" + name + "' has an empty body", true};
	}
	return {body, false};
}

ToolResult run_websearch(const json& input) {
	const std::string query = input.value("query", std::string{});
	if (query.empty()) {
		return {"error: WebSearch requires a `query` argument", true};
	}
	const char* key = std::getenv("BRAVE_SEARCH_API_KEY");  // flawfinder: ignore
	if (!key || !*key) {
		return {"error: BRAVE_SEARCH_API_KEY is not set; get a free key at "
				"https://brave.com/search/api/", true};
	}

	CURL* curl = curl_easy_init();
	if (!curl) return {"error: curl_easy_init failed", true};

	char* escaped = curl_easy_escape(curl, query.c_str(), static_cast<int>(query.size()));
	std::string url = "https://api.search.brave.com/res/v1/web/search?q=";
	url += (escaped ? escaped : "");
	curl_free(escaped);

	curl_slist* headers = nullptr;
	headers = curl_slist_append(headers, ("x-subscription-token: " + std::string(key)).c_str());
	headers = curl_slist_append(headers, "accept: application/json");

	std::string body;
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_to_string);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "haiku-claude-cli/0.10");
	curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

	const CURLcode res = curl_easy_perform(curl);
	long http_code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);

	if (res != CURLE_OK) {
		return {std::string("error: ") + curl_easy_strerror(res), true};
	}
	if (http_code != 200) {
		return {"error: Brave Search HTTP " + std::to_string(http_code) + ": " + body, true};
	}

	try {
		const json j = json::parse(body);
		if (!j.contains("web") || !j["web"].contains("results")
			|| !j["web"]["results"].is_array()) {
			return {"(no results)", false};
		}
		std::ostringstream out;
		int shown = 0;
		for (const auto& r : j["web"]["results"]) {
			if (shown >= 10) break;
			if (shown > 0) out << "\n";
			out << "- " << r.value("title", std::string{}) << "\n"
				<< "  " << r.value("url",   std::string{}) << "\n"
				<< "  " << r.value("description", std::string{});
			++shown;
		}
		if (shown == 0) return {"(no results)", false};
		return {out.str(), false};
	} catch (const json::exception& e) {
		return {std::string("error: failed to parse search response: ") + e.what(), true};
	}
}

ToolResult run_webfetch(const json& input) {
	const std::string url = input.value("url", std::string{});
	if (url.empty()) {
		return {"error: WebFetch requires a `url` argument", true};
	}
	const int max_bytes = (input.contains("max_bytes") && input["max_bytes"].is_number())
	                    ? input["max_bytes"].get<int>() : 32 * 1024;

	CURL* curl = curl_easy_init();
	if (!curl) return {"error: curl_easy_init failed", true};

	std::string body;
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_to_string);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "haiku-claude-cli/0.10");
	curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

	const CURLcode res = curl_easy_perform(curl);
	long http_code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	char* content_type = nullptr;
	curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type);
	std::string ct = content_type ? content_type : "";
	curl_easy_cleanup(curl);

	if (res != CURLE_OK) {
		return {std::string("error: ") + curl_easy_strerror(res), true};
	}
	if (http_code < 200 || http_code >= 400) {
		return {"error: HTTP " + std::to_string(http_code), true};
	}

	const bool truncated = static_cast<int>(body.size()) > max_bytes;
	if (truncated) {
		body.resize(static_cast<size_t>(max_bytes));
	}

	std::string out;
	out += "HTTP " + std::to_string(http_code);
	if (!ct.empty()) out += "  (" + ct + ")";
	out += "\n\n";
	out += body;
	if (truncated) out += "\n\n[... truncated at " + std::to_string(max_bytes) + " bytes]";
	return {out, false};
}

// ── Child-process spawn + capture ───────────────────────────────────────
// Shared by Bash (which execs `sh -c`) and ReadOnlyShell (which execs a
// vetted program directly, with no shell anywhere). One copy of the
// fork/poll/timeout/kill logic means the read-only path inherits the
// cancellation behaviour that was debugged once for Bash.
struct CaptureResult {
	bool        spawn_failed = false;   // could not even start
	std::string spawn_error;
	std::string output;
	bool        interrupted = false;    // Esc / Ctrl+C
	bool        timed_out   = false;
	bool        exited      = false;    // WIFEXITED
	int         exit_code   = 0;
};

CaptureResult spawn_capture(const std::string& file,
                           const std::vector<std::string>& argv,
                           int timeout) {
	CaptureResult res;

	int pipefd[2];
	if (pipe(pipefd) != 0) {
		res.spawn_failed = true;
		res.spawn_error  = std::string("pipe() failed: ") + std::strerror(errno);
		return res;
	}

	// Resolved/built before fork(): RootDir() and c_str() bookkeeping
	// allocate, and only async-signal-safe calls are legal in the child of
	// a multi-threaded process.
	const std::string root = RootDir();
	std::vector<char*> cargv;
	cargv.reserve(argv.size() + 1);
	for (const auto& a : argv)
		cargv.push_back(const_cast<char*>(a.c_str()));
	cargv.push_back(nullptr);

	const pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		res.spawn_failed = true;
		res.spawn_error  = std::string("fork() failed: ") + std::strerror(errno);
		return res;
	}

	if (pid == 0) {
		// Put the child in its own process group so we can kill the
		// whole group (child + any grandchildren) cleanly on cancel.
		setsid();
		// Run in the session's working directory. Failing closed matters:
		// silently running a command in the wrong tree is worse than an
		// error the model can see and correct.
		if (!root.empty() && chdir(root.c_str()) != 0) _exit(126);
		// Redirect stdin to /dev/null so the child cannot read from or
		// corrupt the parent's terminal — which could cause the REPL to
		// see a spurious EOF and exit after the turn.
		const int devnull = ::open("/dev/null", O_RDONLY);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			if (devnull > STDERR_FILENO) close(devnull);
		}
		close(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
		if (dup2(pipefd[1], STDERR_FILENO) < 0) _exit(126);
		close(pipefd[1]);
		execvp(file.c_str(), cargv.data());  // flawfinder: ignore
		_exit(127);
	}

	close(pipefd[1]);

	const auto start_time  = std::chrono::steady_clock::now();
	const bool has_timeout = (timeout > 0);

	char buf[4096];
	bool killed = false;

	// Poll the read end in short bursts so we can react to g_interrupted
	// (Esc / Ctrl+C) or a timeout without blocking indefinitely in read().
	while (true) {
		if (g_interrupted) {
			killed = true;
			res.interrupted = true;
			break;
		}
		if (has_timeout) {
			const double elapsed = std::chrono::duration<double>(
				std::chrono::steady_clock::now() - start_time).count();
			if (elapsed >= static_cast<double>(timeout)) {
				killed = true;
				res.timed_out = true;
				break;
			}
		}

		struct pollfd pfd {};
		pfd.fd     = pipefd[0];
		pfd.events = POLLIN;
		const int r = ::poll(&pfd, 1, 100); // 100 ms tick
		if (r < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (r == 0) continue; // timeout tick — loop back to check flags

		if (!(pfd.revents & POLLIN)) break; // HUP / ERR — child closed pipe
		const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
		if (n <= 0) break; // EOF
		res.output.append(buf, static_cast<size_t>(n));
	}

	close(pipefd[0]);

	if (killed) {
		// Kill the entire process group (negative pid = pgid from setsid).
		::kill(-pid, SIGTERM);
		// Give it a moment to die gracefully, then SIGKILL.
		struct timespec ts { 0, 200'000'000 }; // 200 ms
		::nanosleep(&ts, nullptr);
		::kill(-pid, SIGKILL);
	}

	int status = 0;
	waitpid(pid, &status, 0);

	res.exited = WIFEXITED(status);
	if (res.exited) res.exit_code = WEXITSTATUS(status);
	return res;
}

ToolResult run_bash(const json& input) {
	const std::string command  = input.value("command", std::string{});
	const int         timeout  = (input.contains("timeout_seconds") && input["timeout_seconds"].is_number())
	                           ? input["timeout_seconds"].get<int>() : 60;
	if (command.empty()) {
		return {"error: Bash requires a `command` argument", true};
	}

	CaptureResult cap = spawn_capture("sh", {"sh", "-c", command}, timeout);
	if (cap.spawn_failed) {
		return {"error: " + cap.spawn_error, true};
	}
	if (cap.interrupted) {
		return {"[interrupted]", true};
	}
	if (cap.timed_out) {
		return {"error: command timed out after " + std::to_string(timeout) + "s\n"
		        + cap.output, true};
	}

	std::string output = CapOutput("bash", std::move(cap.output));

	if (!cap.exited) {
		return {"error: shell terminated abnormally (output: " + output + ")", true};
	}
	if (cap.exit_code != 0) {
		return {"exit " + std::to_string(cap.exit_code) + "\n" + output, true};
	}
	return {output.empty() ? "(no output)" : output, false};
}

// ── ReadOnlyShell ───────────────────────────────────────────────────────
// A shell-shaped tool that is honestly read-only, and therefore needs no
// permission prompt and is usable in Plan Mode.
//
// THERE IS NO SHELL HERE. The command string is split into argv in-process
// and exec'd directly. That is not a stylistic preference: an allowlist
// applied to a string handed to `sh -c` cannot be made read-only, because
// `$(...)`, backticks, `>`, `;`, `|` and `find -exec` all reach arbitrary
// code, and Haiku offers no seccomp or sandbox to fall back on. A tool
// that reports IsReadOnly() == true while being bypassable is worse than
// no tool at all, because IsReadOnly() is precisely the predicate Plan
// Mode trusts to decide what may run unsupervised.
//
// ⚠️  THE ENUMERATIONS BELOW ARE LOAD-BEARING, NOT DECORATION. They are
// allowlists: anything not named is refused. Adding a program here is an
// assertion that NO combination of its flags can write to the filesystem,
// spawn another program, or otherwise escape — and if it has any such
// flag you must police it the way kFindFlags polices find's. Denylisting
// the dangerous flags you happen to remember is how this gets broken.
//
// `git` was considered for v1 and deliberately left out. It is arbitrary
// code execution *before* you reach a subcommand, so permitting only
// log/status/show/diff is not sufficient: `git -c alias.x='!sh -c …' x`
// gets a shell, and --exec-path relocates the binaries git trusts.
// Adding it would require refusing the pre-subcommand options -c,
// --exec-path, -C, --git-dir and --work-tree, and pinning GIT_PAGER=cat
// so it cannot hand control to a pager. Do not add it without all of
// that; `git log` through the ordinary Bash tool is one prompt away.
namespace {

// Programs that may be exec'd. Read-only by construction.
const char* const kReadOnlyPrograms[] = {
	"find", "ls", "cat", "head", "tail", "wc", "file", "stat", "df",
	"uname",
	// Haiku BFS query/attribute readers. On other platforms execvp
	// simply fails, which surfaces as a normal command error.
	"listattr", "catattr", "query",
};

// find's flag allowlist. find is the one entry that is NOT read-only by
// itself: it has a built-in exec (-exec/-execdir/-ok/-okdir), a built-in
// delete (-delete) and built-in file writers (-fprintf/-fls/-fprint/
// -fprint0). Allowlisting the flags we want means a future find version
// that grows a new escape is refused by default instead of passed
// through, which a denylist would not give us.
const char* const kFindFlags[] = {
	"-name", "-iname", "-type", "-path", "-ipath",
	"-maxdepth", "-mindepth", "-size", "-empty",
	"-newer", "-mtime", "-mmin",
	"-print", "-print0",
	"-not", "-a", "-o", "-prune", "-depth",
};

bool in_list(const char* const* list, size_t n, const std::string& s) {
	for (size_t i = 0; i < n; i++)
		if (s == list[i]) return true;
	return false;
}

// `-5` in `find -mtime -5` is an operand, not a flag, so it must not be
// checked against the flag allowlist. Matches [+-]?digits with an
// optional unit suffix (find's -size takes k/M/G/c/w/b).
bool is_numeric_operand(const std::string& t) {
	size_t i = (t.size() > 1 && (t[0] == '-' || t[0] == '+')) ? 1 : 0;
	if (i >= t.size() || !isdigit(static_cast<unsigned char>(t[i]))) return false;
	while (i < t.size() && isdigit(static_cast<unsigned char>(t[i]))) i++;
	while (i < t.size() && isalpha(static_cast<unsigned char>(t[i]))) i++;
	return i == t.size();
}

// Split on whitespace, honouring single and double quotes as grouping
// only. There is no escape processing and no variable/glob expansion,
// because there is nothing here that would do the expanding — quotes
// exist purely so `find . -name '*.cpp'` can pass a literal `*.cpp`
// through as one argument.
bool tokenize_argv(const std::string& cmd, std::vector<std::string>* out,
                   std::string* error) {
	std::string cur;
	bool in_tok = false;
	char quote  = '\0';
	for (size_t i = 0; i < cmd.size(); i++) {
		const char c = cmd[i];
		if (quote != '\0') {
			if (c == quote) quote = '\0';
			else            cur += c;
			continue;
		}
		if (c == '\'' || c == '"') {
			quote  = c;
			in_tok = true;
			continue;
		}
		if (isspace(static_cast<unsigned char>(c))) {
			if (in_tok) { out->push_back(cur); cur.clear(); in_tok = false; }
			continue;
		}
		cur += c;
		in_tok = true;
	}
	if (quote != '\0') {
		*error = "unterminated quote";
		return false;
	}
	if (in_tok) out->push_back(cur);
	return true;
}

} // namespace

ToolResult run_readonly_shell(const json& input) {
	const std::string command = input.value("command", std::string{});
	const int timeout = (input.contains("timeout_seconds")
	                     && input["timeout_seconds"].is_number())
	                  ? input["timeout_seconds"].get<int>() : 30;
	if (command.empty())
		return {"error: ReadOnlyShell requires a `command` argument", true};

	// Refuse shell metacharacters outright. There is no shell to interpret
	// them, so their presence means the model expected one and the command
	// would silently not mean what it says. Refusing is strictly better
	// than running something subtly different from what was intended.
	for (const char c : command) {
		if (std::strchr(";|&><$`(){}\n", c) != nullptr) {
			return {std::string("error: ReadOnlyShell does not run a shell, so `")
			        + c + "` cannot be used (no pipes, redirection, "
			        "substitution, grouping or chaining). Run one program at a "
			        "time, or use the Bash tool, which prompts for permission.",
			        true};
		}
	}

	std::vector<std::string> argv;
	std::string tok_error;
	if (!tokenize_argv(command, &argv, &tok_error))
		return {"error: ReadOnlyShell: " + tok_error, true};
	if (argv.empty())
		return {"error: ReadOnlyShell requires a `command` argument", true};

	const std::string& prog = argv[0];
	if (!in_list(kReadOnlyPrograms,
	             sizeof(kReadOnlyPrograms) / sizeof(kReadOnlyPrograms[0]), prog)) {
		std::string allowed;
		for (const char* p : kReadOnlyPrograms) {
			if (!allowed.empty()) allowed += ", ";
			allowed += p;
		}
		return {"error: ReadOnlyShell will not run `" + prog
		        + "`. Permitted programs: " + allowed
		        + ". Anything else needs the Bash tool, which prompts for "
		          "permission.", true};
	}

	if (prog == "find") {
		for (size_t i = 1; i < argv.size(); i++) {
			const std::string& t = argv[i];
			if (t.empty() || t[0] != '-')      continue;  // path or operand
			if (is_numeric_operand(t))         continue;  // e.g. -mtime -5
			if (in_list(kFindFlags,
			            sizeof(kFindFlags) / sizeof(kFindFlags[0]), t)) continue;
			return {"error: ReadOnlyShell refuses `find " + t
			        + "`: only an explicit allowlist of find flags is "
			          "permitted, because find can execute (-exec) and delete "
			          "(-delete). Use the Bash tool if you need it.", true};
		}
	}

	// Not a security rule: `tail -f` would simply sit there until the
	// timeout expires, which reads as a hang. Refuse it with an
	// explanation instead.
	if (prog == "tail") {
		for (size_t i = 1; i < argv.size(); i++)
			if (argv[i] == "-f" || argv[i] == "--follow" || argv[i] == "-F")
				return {"error: ReadOnlyShell will not follow a file (`"
				        + argv[i] + "`): it would block until the timeout.",
				        true};
	}

	CaptureResult cap = spawn_capture(prog, argv, timeout);
	if (cap.spawn_failed)
		return {"error: " + cap.spawn_error, true};
	if (cap.interrupted)
		return {"[interrupted]", true};
	if (cap.timed_out)
		return {"error: command timed out after " + std::to_string(timeout)
		        + "s\n" + cap.output, true};

	std::string output = CapOutput("readonlyshell", std::move(cap.output));

	if (!cap.exited)
		return {"error: `" + prog + "` terminated abnormally (output: "
		        + output + ")", true};
	if (cap.exit_code == 127)
		return {"error: `" + prog + "` not found on this system", true};
	if (cap.exit_code != 0)
		return {"exit " + std::to_string(cap.exit_code) + "\n" + output, true};
	return {output.empty() ? "(no output)" : output, false};
}

ToolResult run_glob(const json& input) {
	const std::string pattern = input.value("pattern", std::string{});
	if (pattern.empty()) {
		return {"error: Glob requires a `pattern` argument", true};
	}

	// Anchor a relative pattern to the session root (glob() itself would
	// resolve it against the process cwd).
	const std::string rooted = ResolvePath(pattern);

	glob_t results {};
	const int rc = glob(rooted.c_str(), GLOB_NOSORT, nullptr, &results);
	if (rc == GLOB_NOMATCH) {
		globfree(&results);
		return {"(no matches for " + pattern + ")", false};
	}
	if (rc != 0) {
		globfree(&results);
		return {std::string("error: glob failed (") + std::strerror(errno) + ")", true};
	}

	struct Entry {
		std::string path;
		time_t      mtime = 0;
	};
	std::vector<Entry> entries;
	entries.reserve(results.gl_pathc);
	for (size_t i = 0; i < results.gl_pathc; ++i) {
		Entry e;
		e.path = results.gl_pathv[i];
		struct stat st {};
		if (stat(e.path.c_str(), &st) == 0) {
			e.mtime = st.st_mtime;
		}
		entries.push_back(std::move(e));
	}
	globfree(&results);

	std::sort(entries.begin(), entries.end(),
			  [](const Entry& a, const Entry& b) { return a.mtime > b.mtime; });

	// Report paths in the same shape the caller asked in: a relative pattern
	// gets relative results (unchanged CLI behaviour), an absolute pattern
	// gets absolute ones. Only the anchoring changed, not the output.
	std::string strip;
	if (!pattern.empty() && pattern[0] != '/') {
		const std::string root = RootDir();
		if (!root.empty()) strip = root + "/";
	}

	std::ostringstream out;
	for (size_t i = 0; i < entries.size(); ++i) {
		if (i > 0) out << '\n';
		const std::string& full = entries[i].path;
		if (!strip.empty() && full.compare(0, strip.size(), strip) == 0)
			out << full.substr(strip.size());
		else
			out << full;
	}
	return {out.str(), false};
}

ToolResult run_grep(const json& input) {
	const std::string pattern = input.value("pattern", std::string{});
	const std::string path    = input.value("path",    std::string{"."});
	const bool case_insensitive = input.value("case_insensitive", false);

	if (pattern.empty()) {
		return {"error: Grep requires a `pattern` argument", true};
	}

	std::vector<const char*> argv;
	argv.push_back("grep");
	argv.push_back("-rn");
	argv.push_back("-H");
	argv.push_back("--color=never");
	if (case_insensitive) argv.push_back("-i");
	argv.push_back("-e");
	argv.push_back(pattern.c_str());
	argv.push_back("--");
	argv.push_back(path.c_str());
	argv.push_back(nullptr);

	int pipefd[2];
	if (pipe(pipefd) != 0) {
		return {std::string("error: pipe() failed: ") + std::strerror(errno), true};
	}

	// Resolved before fork(): RootDir() allocates, and only async-signal-safe
	// calls are legal in the child of a multi-threaded process.
	const std::string root = RootDir();

	const pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return {std::string("error: fork() failed: ") + std::strerror(errno), true};
	}

	if (pid == 0) {
		setsid(); // own process group so kill(-pid, ...) reaches it
		// Redirect stdin to /dev/null — grep reads stdin only when no
		// files are given; this also prevents tty inheritance.
		// Run in the session's working directory. Failing closed matters:
		// silently running a command in the wrong tree is worse than an
		// error the model can see and correct.
		if (!root.empty() && chdir(root.c_str()) != 0) _exit(126);
		const int devnull = ::open("/dev/null", O_RDONLY);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			if (devnull > STDERR_FILENO) close(devnull);
		}
		close(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
		if (dup2(pipefd[1], STDERR_FILENO) < 0) _exit(126);
		close(pipefd[1]);
		execvp("grep", const_cast<char* const*>(argv.data()));  // flawfinder: ignore
		_exit(127);
	}

	close(pipefd[1]);
	std::string output;
	char        buf[4096];
	bool        killed = false;

	while (true) {
		if (g_interrupted) { killed = true; break; }

		struct pollfd pfd {};
		pfd.fd     = pipefd[0];
		pfd.events = POLLIN;
		const int r = ::poll(&pfd, 1, 100); // 100 ms tick
		if (r < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (r == 0) continue; // tick — recheck g_interrupted

		if (!(pfd.revents & POLLIN)) break; // HUP/ERR
		const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
		if (n <= 0) break; // EOF
		output.append(buf, static_cast<size_t>(n));
	}
	close(pipefd[0]);

	if (killed) {
		::kill(-pid, SIGTERM);
		struct timespec ts { 0, 200'000'000 };
		::nanosleep(&ts, nullptr);
		::kill(-pid, SIGKILL);
	}

	int status = 0;
	waitpid(pid, &status, 0);

	if (killed) return {"[interrupted]", true};

	if (!WIFEXITED(status)) {
		return {"error: grep terminated abnormally", true};
	}
	const int code = WEXITSTATUS(status);
	if (code == 1) {
		return {"(no matches for " + pattern + " in " + path + ")", false};
	}
	if (code == 127 || code == 126) {
		return {"error: grep not found on PATH", true};
	}
	if (code != 0) {
		return {"error: grep exited with code " + std::to_string(code)
				+ (output.empty() ? "" : ": " + output), true};
	}

	return {CapOutput("grep", std::move(output)), false};
}

} // namespace

namespace {

json builtin_definitions() {
	return json::array({
		{
			{"name", "Read"},
			{"description",
				"Read a text file from the local filesystem and return its contents. "
				"Use start_line and end_line (both 1-indexed, inclusive) to read a "
				"specific range; omit them to read the whole file. Returns an error "
				"message on failure."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"path", {
						{"type", "string"},
						{"description", "Path to read, absolute or relative to the CLI's current working directory."},
					}},
					{"start_line", {
						{"type", "integer"},
						{"description", "Optional 1-indexed inclusive start line."},
					}},
					{"end_line", {
						{"type", "integer"},
						{"description", "Optional 1-indexed inclusive end line."},
					}},
				}},
				{"required", json::array({"path"})},
			}},
		},
		{
			{"name", "Task"},
			{"description",
				"Spawn a focused sub-agent to answer a self-contained question. "
				"The sub-agent runs as a fresh Claude turn in its own context and "
				"does not share the parent's conversation history — useful for "
				"delegating work that would otherwise pollute the main context "
				"(summarization, translation, codebase exploration, etc.). The "
				"final assistant text is returned as this tool's result. Set "
				"`subagent_type` to the name of a configured subagent (see the "
				"system prompt's subagent list) to run with that agent's "
				"specialized system prompt and model; omit it for a generic "
				"sub-agent."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"description", {
						{"type", "string"},
						{"description", "Short label for the sub-task (displayed to the user)."},
					}},
					{"prompt", {
						{"type", "string"},
						{"description", "Full task prompt sent to the sub-agent."},
					}},
					{"subagent_type", {
						{"type", "string"},
						{"description", "Optional name of a configured subagent to delegate to."},
					}},
				}},
				{"required", json::array({"prompt"})},
			}},
		},
		{
			{"name", "StartTask"},
			{"description",
				"Start a sub-agent in the background and return immediately "
				"with a task id \xE2\x80\x94 the non-blocking sibling of Task, "
				"as Assign is to Ask. Use it when the sub-task is slow and you "
				"have other useful work to do meanwhile; use Task when you need "
				"the answer before you can continue. Collect the result later "
				"with TaskStatus, which keeps it retrievable for the rest of "
				"the session. Background tasks are abandoned if the session "
				"ends or you stop the turn, so do not start one whose result "
				"you will not come back for. The sub-agent has READ-ONLY tools "
				"(Read, Grep, Glob, ReadOnlyShell, WebFetch, Skill, \xE2\x80\xA6) "
				"within the role's allow-list: it can investigate and report, "
				"but cannot write, edit, run Bash or ask anyone. The result "
				"ends with the list of tool calls it made, so you can tell what "
				"it actually checked.\n\n"
				"To hand the task to a TEAM MEMBER instead, pass `person`: a "
				"name, or a role (a free person in it is chosen). They do it in "
				"their own conversation with their own role, memory and tools "
				"\xE2\x80\x94 so they can change things \xE2\x80\x94 while you "
				"carry on; TaskStatus returns their reply. It is Ask without "
				"the wait. Use Assign instead to leave it on the board for "
				"later."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"description", {
						{"type", "string"},
						{"description", "Short label for the sub-task (displayed to the user)."},
					}},
					{"prompt", {
						{"type", "string"},
						{"description", "Full task prompt sent to the sub-agent."},
					}},
					{"subagent_type", {
						{"type", "string"},
						{"description", "Optional name of a configured subagent to delegate to."},
					}},
					{"person", {
						{"type", "string"},
						{"description", "Optional: hand the task to this team member (a name, or a role for whoever in it is free) instead of a sub-agent."},
					}},
				}},
				{"required", json::array({"prompt"})},
			}},
		},
		{
			{"name", "TaskStatus"},
			{"description",
				"Check on sub-agents started with StartTask. With an `id`, "
				"reports whether that task is still running, finished or "
				"failed, and returns its output once it has finished. Without "
				"an `id`, lists every task this session started. Reading a "
				"result does not consume it \xE2\x80\x94 it stays retrievable. "
				"Do not call this in a tight loop waiting for a result; do "
				"other work between checks."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"id", {
						{"type", "string"},
						{"description", "Task id returned by StartTask. Omit to list all tasks."},
					}},
				}},
				{"required", json::array()},
			}},
		},
		{
			{"name", "ReadOnlyShell"},
			{"description",
				"Run one read-only command with no permission prompt, and "
				"usable in Plan Mode. There is NO SHELL: the command is split "
				"into arguments and the program is run directly, so pipes, "
				"redirection, command substitution, globbing and chaining "
				"(| > < ; & $ ` () {}) are all refused rather than "
				"misinterpreted. Only these programs may be run: find, ls, "
				"cat, head, tail, wc, file, stat, df, uname, listattr, "
				"catattr, query. find is restricted to search flags (-name, "
				"-type, -maxdepth, -size, -mtime \xE2\x80\xA6); -exec and "
				"-delete are refused. Quote an argument to keep it whole, e.g. "
				"find . -name '*.cpp' \xE2\x80\x94 the pattern reaches find "
				"literally because nothing expands it first. For anything "
				"else, use Bash, which prompts for permission."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"command", {
						{"type", "string"},
						{"description", "The command to run, e.g. \"find . -name '*.h' -maxdepth 2\"."},
					}},
					{"timeout_seconds", {
						{"type", "integer"},
						{"description", "Kill the command after this many seconds (default 30)."},
					}},
				}},
				{"required", json::array({"command"})},
			}},
		},
		{
			{"name", "TodoWrite"},
			{"description",
				"Replace the current in-session todo list. Use this to plan "
				"multi-step work and check items off as they finish. The list is "
				"process-scoped — it does not persist across sessions. The user "
				"can view the current list at any time with the /todos slash "
				"command."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"todos", {
						{"type", "array"},
						{"description", "Full replacement list of todo items."},
						{"items", {
							{"type", "object"},
							{"properties", {
								{"content", {{"type", "string"}}},
								{"status",  {
									{"type", "string"},
									{"enum", json::array({"pending", "in_progress", "completed"})},
								}},
							}},
							{"required", json::array({"content"})},
						}},
					}},
				}},
				{"required", json::array({"todos"})},
			}},
		},
		{
			{"name", "TodoRead"},
			{"description",
				"Return the current in-session todo list as a simple checklist."},
			{"input_schema", {
				{"type", "object"},
				{"properties", json::object()},
			}},
		},
		{
			{"name", "WebFetch"},
			{"description",
				"Fetch a URL via HTTPS and return the response body. Follows up to "
				"5 redirects, times out after 30 seconds, and truncates the body to "
				"`max_bytes` (default 32768). The first line of the result shows "
				"HTTP status and content-type."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"url", {
						{"type", "string"},
						{"description", "Absolute URL to fetch."},
					}},
					{"max_bytes", {
						{"type", "integer"},
						{"description", "Truncate the body to this many bytes."},
					}},
				}},
				{"required", json::array({"url"})},
			}},
		},
		{
			{"name", "Edit"},
			{"description",
				"Replace an exact string in a file with a new string. old_string "
				"must appear verbatim (case-sensitive, whitespace-sensitive). By "
				"default the match must be unique; set replace_all=true to replace "
				"every occurrence. Requires user permission on first use; the "
				"Preview shows the line number plus a block-style diff of the "
				"change."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"path", {
						{"type", "string"},
						{"description", "File path to edit."},
					}},
					{"old_string", {
						{"type", "string"},
						{"description", "Exact text to find in the file."},
					}},
					{"new_string", {
						{"type", "string"},
						{"description", "Replacement text."},
					}},
					{"replace_all", {
						{"type", "boolean"},
						{"description", "Replace every occurrence instead of requiring a unique match."},
					}},
				}},
				{"required", json::array({"path", "old_string", "new_string"})},
			}},
		},
		{
			{"name", "Write"},
			{"description",
				"Create a file or overwrite an existing one with the given content. "
				"Parent directories are created if needed. Requires user permission "
				"on first use; the Preview shows byte count, line count, and the "
				"first 10 lines of the new content before the prompt. Writes outside "
				"the current working directory are permitted but flagged in the "
				"Preview."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"path", {
						{"type", "string"},
						{"description", "File path to write, absolute or relative to cwd."},
					}},
					{"content", {
						{"type", "string"},
						{"description", "Full text contents to write."},
					}},
				}},
				{"required", json::array({"path", "content"})},
			}},
		},
		{
			{"name", "Bash"},
			{"description",
				"Run a shell command via `sh -c` and return its combined stdout+stderr "
				"plus exit code. Output over 32 KiB is saved to a file and replaced "
				"by a head+tail preview naming that path. The user is prompted "
				"for permission on the first Bash call of each session unless they "
				"pre-approved Bash; answer (a)lways to skip subsequent prompts. "
				"Prefer Read/Glob/Grep for pure inspection."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"command", {
						{"type", "string"},
						{"description", "Shell command line to execute."},
					}},
				}},
				{"required", json::array({"command"})},
			}},
		},
		{
			{"name", "Grep"},
			{"description",
				"Search for a pattern across files under a directory. Uses POSIX "
				"grep -rn internally with -H (always-show-filename). Returns matches "
				"in `path:line:match` format, one per line. Output over 32 KiB is "
				"saved to a file and replaced by a head+tail preview naming that "
				"path — Read it to see the omitted portion."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"pattern", {
						{"type", "string"},
						{"description", "Basic regex pattern passed to grep -e."},
					}},
					{"path", {
						{"type", "string"},
						{"description", "File or directory to search. Defaults to the current working directory."},
					}},
					{"case_insensitive", {
						{"type", "boolean"},
						{"description", "Pass -i to grep for a case-insensitive match."},
					}},
				}},
				{"required", json::array({"pattern"})},
			}},
		},
		{
			{"name", "Glob"},
			{"description",
				"Find files matching a shell-style glob pattern (e.g. 'src/*.cpp', "
				"'*.md', '/boot/home/**'). Returns the matching paths one per line, "
				"sorted by modification time with the most recently changed first. "
				"Uses POSIX glob; recursive '**' support depends on the platform."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"pattern", {
						{"type", "string"},
						{"description", "Glob pattern, e.g. 'src/*.cpp' or '/boot/home/*.md'."},
					}},
				}},
				{"required", json::array({"pattern"})},
			}},
		},
	});
}

// ── BFS attribute tools (Haiku only) ──────────────────────────
//
// These wrap Haiku's command-line attribute/query utilities so
// Claude can use the filesystem as a database. Guarded by
// __HAIKU__ — on macOS/Linux builds the tools simply don't
// exist and Claude never sees them.

#ifdef __HAIKU__

ToolResult exec_capture(const char* const argv[]) {
	int pipefd[2];
	if (pipe(pipefd) != 0) {
		return {std::string("error: pipe() failed: ") + std::strerror(errno), true};
	}
	// Resolved before fork(): RootDir() allocates, and only async-signal-safe
	// calls are legal in the child of a multi-threaded process.
	const std::string root = RootDir();

	const pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]); close(pipefd[1]);
		return {std::string("error: fork() failed: ") + std::strerror(errno), true};
	}
	if (pid == 0) {
		setsid(); // own process group so we can kill descendants
		// Redirect stdin to /dev/null — prevents child from inheriting
		// the parent's terminal and potentially corrupting tty state.
		// Run in the session's working directory. Failing closed matters:
		// silently running a command in the wrong tree is worse than an
		// error the model can see and correct.
		if (!root.empty() && chdir(root.c_str()) != 0) _exit(126);
		const int devnull = ::open("/dev/null", O_RDONLY);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			if (devnull > STDERR_FILENO) close(devnull);
		}
		close(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0) _exit(126);
		if (dup2(pipefd[1], STDERR_FILENO) < 0) _exit(126);
		close(pipefd[1]);
		execvp(argv[0], const_cast<char* const*>(argv));  // flawfinder: ignore
		_exit(127);
	}
	close(pipefd[1]);
	std::string output;
	char        buf[4096];
	bool        killed = false;

	while (true) {
		if (g_interrupted) { killed = true; break; }

		struct pollfd pfd {};
		pfd.fd     = pipefd[0];
		pfd.events = POLLIN;
		const int r = ::poll(&pfd, 1, 100); // 100 ms tick
		if (r < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (r == 0) continue; // tick — recheck g_interrupted

		if (!(pfd.revents & POLLIN)) break; // HUP/ERR
		const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
		if (n <= 0) break; // EOF
		output.append(buf, static_cast<size_t>(n));
	}
	close(pipefd[0]);

	if (killed) {
		::kill(-pid, SIGTERM);
		struct timespec ts { 0, 200'000'000 };
		::nanosleep(&ts, nullptr);
		::kill(-pid, SIGKILL);
	}

	int status = 0;
	waitpid(pid, &status, 0);

	if (killed) return {"[interrupted]", true};

	output = CapOutput("query", std::move(output));
	if (!WIFEXITED(status)) {
		return {"error: command terminated abnormally\n" + output, true};
	}
	const int code = WEXITSTATUS(status);
	if (code != 0 && output.empty()) {
		return {"exit " + std::to_string(code), true};
	}
	if (code != 0) {
		return {"exit " + std::to_string(code) + "\n" + output, true};
	}
	return {output.empty() ? "(no output)" : output, false};
}

ToolResult run_query(const json& input) {
	const std::string expr = input.value("expression", std::string{});
	if (expr.empty()) {
		return {"error: Query requires an `expression` argument", true};
	}
	const std::string vol = input.value("volume", std::string{});
	if (vol.empty()) {
		const char* argv[] = {"query", expr.c_str(), nullptr};
		return exec_capture(argv);
	}
	const char* argv[] = {"query", "-v", vol.c_str(), expr.c_str(), nullptr};
	return exec_capture(argv);
}

ToolResult run_read_attr(const json& input) {
	const std::string path = input.value("path", std::string{});
	if (path.empty()) {
		return {"error: ReadAttr requires a `path` argument", true};
	}
	const auto names = input.value("Names", std::vector<std::string>{});
	if (names.empty()) {
		const char* argv[] = {"listattr", path.c_str(), nullptr};
		return exec_capture(argv);
	}
	std::string combined;
	for (const auto& name : names) {
		const char* argv[] = {"catattr", "-d", name.c_str(), path.c_str(), nullptr};
		auto result = exec_capture(argv);
		if (!combined.empty()) combined += "\n";
		combined += name + " : " + result.content;
		if (result.is_error) combined += " [error]";
	}
	return {combined, false};
}

ToolResult run_write_attr(const json& input) {
	const std::string path  = input.value("path", std::string{});
	const std::string name  = input.value("name", std::string{});
	const std::string value = input.value("value", std::string{});
	const std::string type  = input.value("type", std::string{"string"});
	if (path.empty() || name.empty()) {
		return {"error: WriteAttr requires `path` and `name` arguments", true};
	}
	// Hard-restrict to the claude:* namespace so Claude can't
	// silently overwrite BEOS:TYPE, MAIL:*, Audio:*, or any
	// other system-owned attribute. This restriction replaces
	// the old per-call permission prompt: WriteAttr is now
	// auto-approved, safety comes from the namespace gate.
	if (name.rfind("claude:", 0) != 0) {
		return {"error: WriteAttr is restricted to the claude:* namespace "
				"(got '" + name + "'). Use claude:summary, "
				"claude:component, claude:reviewed, etc.", true};
	}
	const char* argv[] = {"addattr", "-t", type.c_str(),
						  name.c_str(), value.c_str(),
						  path.c_str(), nullptr};
	return exec_capture(argv);
}

ToolResult run_index_attr(const json& input) {
	const std::string name = input.value("name", std::string{});
	const std::string type = input.value("type", std::string{});
	if (name.empty() || type.empty()) {
		return {"error: IndexAttr requires `name` and `type` arguments", true};
	}
	const char* argv[] = {"mkindex", "-t", type.c_str(),
						  name.c_str(), nullptr};
	return exec_capture(argv);
}

std::string preview_write_attr(const json& input) {
	const std::string path  = input.value("path", std::string{});
	const std::string name  = input.value("name", std::string{});
	const std::string value = input.value("value", std::string{});
	const std::string type  = input.value("type", std::string{"string"});
	const std::string label = "Write attribute  " + name + " (" + type + ")";
	return make_preview_block(label, path, {}, value, {}, {});
}

std::string preview_index_attr(const json& input) {
	const std::string name = input.value("name", std::string{});
	const std::string type = input.value("type", std::string{});
	return "  -> IndexAttr: mkindex -t " + type + " " + name + "\n"
		 + "     WARNING: creates a volume-level index";
}

json haiku_definitions() {
	return json::array({
		{
			{"name", "Query"},
			{"description",
				"Execute a BFS filesystem query and return matching file paths. "
				"Uses Haiku's indexed attribute system for O(1) lookups instead "
				"of directory traversal. Example expressions: "
				"'BEOS:TYPE == \"text/x-source-code\"', "
				"'name == \"*.cpp\" && last_modified > %1hour%', "
				"'claude:component == \"networking\"'. "
				"Returns one path per line. Output over 32 KiB is saved to a file "
				"and replaced by a head+tail preview naming that path."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"expression", {
						{"type", "string"},
						{"description", "BFS query expression."},
					}},
					{"volume", {
						{"type", "string"},
						{"description", "Volume to search. Defaults to the volume containing cwd."},
					}},
				}},
				{"required", json::array({"expression"})},
			}},
		},
		{
			{"name", "ReadAttr"},
			{"description",
				"Read extended attributes from a file on Haiku's BFS filesystem. "
				"Pass specific attribute Names to read their values, or pass an "
				"empty Names array to list all attributes and their types. "
				"Useful for reading claude:summary, BEOS:TYPE, Audio:Artist, "
				"and any other metadata stored on the file."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"path", {
						{"type", "string"},
						{"description", "File path to read attributes from."},
					}},
					{"Names", {
						{"type", "array"},
						{"items", {{"type", "string"}}},
						{"description", "Attribute Names to read. Empty or omitted = list all."},
					}},
				}},
				{"required", json::array({"path"})},
			}},
		},
		{
			{"name", "WriteAttr"},
			{"description",
				"Write a typed extended attribute to a file on Haiku's BFS "
				"filesystem. Auto-approved — no permission prompt. Restricted "
				"to the claude:* namespace (claude:summary, claude:component, "
				"claude:reviewed, etc.) so it can't overwrite system "
				"attributes like BEOS:TYPE, MAIL:*, or Audio:*. Attributes "
				"survive git operations and branch switches, so use them to "
				"persist understanding across sessions."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"path", {
						{"type", "string"},
						{"description", "File path to write the attribute on."},
					}},
					{"name", {
						{"type", "string"},
						{"description", "Attribute name, e.g. 'claude:summary'."},
					}},
					{"type", {
						{"type", "string"},
						{"enum", {"string", "int32", "int64", "float", "double", "bool"}},
						{"description", "Attribute type. Defaults to string."},
					}},
					{"value", {
						{"type", "string"},
						{"description", "Value to write."},
					}},
				}},
				{"required", json::array({"path", "name", "value"})},
			}},
		},
		{
			{"name", "IndexAttr"},
			{"description",
				"Create a BFS attribute index on the current volume so that "
				"Query can search by this attribute in O(1). Only needs to be "
				"done once per attribute name per volume. Example: index "
				"'claude:component' as string so 'Query claude:component == "
				"\"networking\"' returns instantly. Requires user permission "
				"(modifies volume-level state)."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"name", {
						{"type", "string"},
						{"description", "Attribute name to index, e.g. 'claude:component'."},
					}},
					{"type", {
						{"type", "string"},
						{"enum", {"string", "int32", "int64", "float", "double"}},
						{"description", "Index type."},
					}},
				}},
				{"required", json::array({"name", "type"})},
			}},
		},
	});
}
#endif // __HAIKU__

} // namespace

json Definitions() {
	json out = builtin_definitions();

	// Skill — only offered when there is at least one model-invocable
	// skill, so a fresh install doesn't advertise a tool that can only
	// return errors. The available names go in the schema as an enum so
	// the model picks a real skill instead of inventing one.
	{
		json names = json::array();
		for (const auto& s : skills::All()) {
			if (s.disableModelInvocation) continue;   // user-invoke-only
			if (s.state == "archived")    continue;   // aged out of the prompt
			names.push_back(s.name);
		}
		if (!names.empty()) {
			out.push_back({
				{"name", "Skill"},
				{"description",
					"Load the full instructions for an Agent Skill. The system "
					"prompt lists only each skill's name and a one-line "
					"description; call this to get the actual procedure before "
					"acting on it. Do not guess a skill's steps from its "
					"description — load it first."},
				{"input_schema", {
					{"type", "object"},
					{"properties", {
						{"name", {
							{"type", "string"},
							{"enum", names},
							{"description", "The skill to load."},
						}},
						{"args", {
							{"type", "string"},
							{"description",
								"Optional argument text substituted for "
								"{{args}} in the skill body."},
						}},
					}},
					{"required", json::array({"name"})},
				}},
			});
		}
	}

	if (const char* key = std::getenv("BRAVE_SEARCH_API_KEY"); key && *key) {  // flawfinder: ignore
		out.push_back({
			{"name", "WebSearch"},
			{"description",
				"Search the web via the Brave Search API. Returns up to 10 "
				"results as title/url/description blocks. Requires "
				"BRAVE_SEARCH_API_KEY in the environment."},
			{"input_schema", {
				{"type", "object"},
				{"properties", {
					{"query", {
						{"type", "string"},
						{"description", "Search query string."},
					}},
				}},
				{"required", json::array({"query"})},
			}},
		});
	}
#ifdef __HAIKU__
	for (const auto& t : haiku_definitions()) out.push_back(t);
#endif
	for (const auto& t : mcp::ToolDefinitions()) out.push_back(t);
	// Ask / Assign: only when a team exists (GUI with people in the tree).
	{
		const json ask = ask_definition();
		if (!ask.is_null()) out.push_back(ask);
		const json assign = assign_definition();
		if (!assign.is_null()) out.push_back(assign);
		// Report needs no team, only a project — but it is installed by
		// the same GUI hook, so it appears and disappears with them.
		const json report = report_definition();
		if (!report.is_null()) out.push_back(report);
		const json writeSkill = write_skill_definition();
		if (!writeSkill.is_null()) out.push_back(writeSkill);
		// Likewise the schedule: project state, installed by the same GUI
		// hook. ScheduleList survives the plan-mode filter below;
		// Schedule does not, by design.
		const json schedList = schedule_list_definition();
		if (!schedList.is_null()) out.push_back(schedList);
		const json sched = schedule_definition();
		if (!sched.is_null()) out.push_back(sched);
	}

	// Plan mode: strip every tool that could mutate state so the model can
	// research and propose a plan but physically cannot act.
	if (api::PlanModeActive()) {
		json filtered = json::array();
		for (const auto& t : out)
			if (IsReadOnly(t.value("name", std::string{})))
				filtered.push_back(t);
		out = std::move(filtered);
	}

	// Role allow-list: offer only what this turn's role may use, so the
	// model never sees — and so never argues for — a tool it cannot have.
	if (!CurrentContext().allowedTools.empty()) {
		json filtered = json::array();
		for (const auto& t : out)
			if (ToolAllowed(t.value("name", std::string{})))
				filtered.push_back(t);
		return filtered;
	}
	return out;
}

ToolResult Run(const std::string& name, const json& input) {
	// Second line of defence behind Definitions(): a call for a tool this
	// role was not offered is refused, not executed.
	if (!ToolAllowed(name)) {
		return {"error: the tool `" + name + "` is not available to this role. "
		        "Ask a colleague whose role has it, or report what you need.",
		        true};
	}
	if (name == "Read")     return run_read(input);
	if (name == "Glob")     return run_glob(input);
	if (name == "Grep")     return run_grep(input);
	if (name == "Bash")     return run_bash(input);
	if (name == "Write")    return run_write(input);
	if (name == "Edit")     return run_edit(input);
	if (name == "WebFetch")  return run_webfetch(input);
	if (name == "WebSearch") return run_websearch(input);
	if (name == "TodoWrite") return run_todowrite(input);
	if (name == "TodoRead")  return run_todoread(input);
	if (name == "Ask")       return run_ask(input);
	if (name == "Assign")    return run_assign(input);
	if (name == "Report")    return run_report(input);
	if (name == "ScheduleList") return run_schedule_list();
	if (name == "Schedule")  return run_schedule(input);
	if (name == "WriteSkill") return run_write_skill(input);
	if (name == "Skill")     return run_skill(input);
	if (name == "Task")      return {"error: Task is handled by the agent loop", true};
	if (name == "StartTask")  return run_start_task(input);
	if (name == "TaskStatus") return run_task_status(input);
	if (name == "ReadOnlyShell") return run_readonly_shell(input);
#ifdef __HAIKU__
	if (name == "Query")     return run_query(input);
	if (name == "ReadAttr")  return run_read_attr(input);
	if (name == "WriteAttr") return run_write_attr(input);
	if (name == "IndexAttr") return run_index_attr(input);
#endif
	if (auto mcp_res = mcp::Run(name, input); mcp_res) return *mcp_res;
	return {"error: unknown tool " + name, true};
}

int EditedLine(const std::string& name, const json& input) {
	if (name == "Write")
		return 1; // top of the new/overwritten file

	if (name == "Edit") {
		const std::string path  = input.value("path",       std::string{});
		const std::string old_s = input.value("old_string", std::string{});
		if (path.empty() || old_s.empty())
			return 0;

		// Recompute the first match position from the *current* file. Called
		// after run_edit has written, but old_string no longer exists in the
		// new content, so read what's on disk and locate where new_string
		// landed instead; fall back to line 1 if anything is off.
		const std::string content = read_file_all(path);
		const std::string new_s   = input.value("new_string", std::string{});
		const size_t match = new_s.empty() ? std::string::npos
		                                   : content.find(new_s);
		if (match == std::string::npos)
			return 1;
		return static_cast<int>(
			std::count(content.begin(), content.begin() + match, '\n')) + 1;
	}

	return 0;
}

bool RequiresPermission(const std::string& name, const json& input) {
	if (name == "Bash" || name == "Write" || name == "Edit") return true;
	// ReadOnlyShell deliberately does NOT prompt — that is the reason it
	// exists. The guarantee rests entirely on run_readonly_shell's program
	// and flag allowlists, so if you loosen those, revisit this line.
	if (name == "ReadOnlyShell") return false;
	// Skill: loading instructions is harmless, but expanding a body that
	// contains !`cmd` executes shell. Typing /skill-name is explicit
	// consent; the model calling the tool is not, so gate that case.
	if (name == "Skill") {
		return skills::BodyRunsShell(input.value("name", std::string{}));
	}
#ifdef __HAIKU__
	// WriteAttr is auto-approved — the claude:* namespace gate
	// inside run_write_attr is the safety layer now. IndexAttr
	// still prompts because it mutates volume-wide BFS state
	// beyond the claude:* scope.
	if (name == "IndexAttr") return true;
#endif
	if (mcp::IsMcpTool(name)) return true;
	return false;
}

bool IsReadOnly(const std::string& name) {
	// Positive allowlist: only tools we can guarantee never touch the
	// filesystem, shell, or external state. TodoWrite mutates only an
	// in-process list, so it's plan-safe.
	if (name == "Read" || name == "Glob" || name == "Grep"
	    || name == "WebFetch" || name == "WebSearch"
	    || name == "Task" || name == "TodoRead" || name == "TodoWrite")
		return true;
	// With `person`, StartTask runs a COLLEAGUE's turn instead, which may
	// use their own tools — but under the caller's plan mode, exactly as
	// Ask does, so in Plan Mode it is read-only too.
	// StartTask/TaskStatus spawn and read a sub-turn that may use ONLY
	// read-only, prompt-free tools (subagent.cpp kSubAgentTools, re-checked
	// against this very function at run time, under plan mode). So it
	// cannot mutate anything either. Same standing as Task. If a tool that
	// is not read-only is ever added to kSubAgentTools, this line is wrong.
	if (name == "StartTask" || name == "TaskStatus") return true;
	// ReadOnlyShell: honestly read-only, because it never runs a shell and
	// only execs programs from an allowlist whose flags are policed. See
	// run_readonly_shell — that enumeration is what this claim rests on.
	if (name == "ReadOnlyShell") return true;
	// Skill is plan-safe: run_skill suppresses !`cmd` execution while
	// plan mode is active, so loading a skill only ever returns text.
	if (name == "Skill") return true;
	// ScheduleList only reads the project's schedule — the same standing
	// as Read. Its mutating half is a SEPARATE tool (Schedule), which is
	// deliberately absent from this allowlist: a job, once created, runs
	// itself repeatedly with nobody watching, which is the last thing
	// Plan Mode should be able to set going. Do not merge the two tools.
	if (name == "ScheduleList") return true;
#ifdef __HAIKU__
	if (name == "Query" || name == "ReadAttr") return true;
#endif
	// Bash, Write, Edit, WriteAttr, IndexAttr, and every MCP tool can
	// mutate — not plan-safe.
	return false;
}

std::string Preview(const std::string& name, const json& input) {
	if (name == "Write") return preview_write(input);
	if (name == "Edit")  return preview_edit(input);
	if (name == "Skill") return preview_skill(input);
	if (name == "Ask" || name == "Assign") {
		// What the permission prompt shows: who, and the request, so the
		// user can judge the delegation before a colleague spends tokens
		// (Ask) or before the board grows (Assign).
		std::string req = input.value("request", std::string{});
		if (req.size() > 400) { req.resize(397); req += "\xE2\x80\xA6"; }
		return name + " " + input.value("person", std::string{}) + ":\n" + req;
	}
	if (name == "Report") {
		// The whole body, capped: a report is the one tool call whose
		// content the user may want to read before it is filed.
		std::string body = input.value("markdown", std::string{});
		if (body.size() > 600) { body.resize(597); body += "\xE2\x80\xA6"; }
		const std::string title = input.value("title", std::string{});
		return "Report" + (title.empty() ? std::string() : " \xE2\x80\x94 " + title)
		     + ":\n" + body;
	}
	if (name == "WriteSkill") {
		// The whole procedure, capped. A skill is followed by whoever
		// comes next, so this is worth reading before it is committed.
		std::string body = input.value("body", std::string{});
		if (body.size() > 900) { body.resize(897); body += "\xE2\x80\xA6"; }
		return "WriteSkill " + input.value("name", std::string{})
		     + (input.value("shared", false) ? " (shared)" : " (your role)")
		     + "\n" + input.value("description", std::string{}) + "\n\n" + body;
	}
	if (name == "Schedule") {
		// A scheduled job is the one tool call that keeps acting after the
		// conversation ends, so the preview shows the whole thing: the
		// clock, the assignee, and the prompt that will run each time.
		const std::string action = input.value("action", std::string{});
		const std::string title  = input.value("title",  std::string{});
		std::string out = "Schedule " + action
		                + (title.empty() ? std::string() : " \xE2\x80\x94 " + title);
		const std::string person = input.value("person", std::string{});
		const std::string every  = input.value("every",  std::string{});
		if (!person.empty()) out += "\nRuns as: " + person;
		if (!every.empty())  out += "\nEvery: "   + every;
		const std::string at = input.value("at", std::string{});
		if (!at.empty())     out += "\nAt: "      + at;
		const std::string qFrom = input.value("quiet_from", std::string{});
		const std::string qTo    = input.value("quiet_to",   std::string{});
		if (!qFrom.empty() || !qTo.empty())
			out += "\nQuiet: " + qFrom + "-" + qTo;
		const std::string newTitle = input.value("new_title", std::string{});
		if (!newTitle.empty()) out += "\nRename to: " + newTitle;
		std::string prompt = input.value("prompt", std::string{});
		if (!prompt.empty()) {
			if (prompt.size() > 600) { prompt.resize(597); prompt += "\xE2\x80\xA6"; }
			out += "\n\n" + prompt;
		}
		return out;
	}
	if (name == "StartTask") {
		// StartTask does not prompt (see RequiresPermission), but a
		// front-end that shows a preview in its tool log wants the same
		// detail Ask/Assign give: who is being asked, and what for.
		std::string req = input.value("prompt", std::string{});
		if (req.size() > 400) { req.resize(397); req += "\xE2\x80\xA6"; }
		const std::string who = input.value("subagent_type", std::string{});
		return "StartTask (background)"
		     + (who.empty() ? std::string() : " \xE2\x86\x92 " + who)
		     + "\n" + input.value("description", std::string{}) + "\n\n" + req;
	}
	if (name == "ReadOnlyShell") {
		// Show the command as it will actually be executed: one argument
		// per line, after tokenizing. This is the preview worth having,
		// because the interesting failure mode is quoting that did not
		// mean what the caller thought it meant — there is no shell to
		// reinterpret it later.
		std::vector<std::string> argv;
		std::string err;
		if (!tokenize_argv(input.value("command", std::string{}), &argv, &err))
			return "ReadOnlyShell: " + err;
		if (argv.empty()) return {};
		std::string out = "runs directly (no shell):\n";
		for (size_t i = 0; i < argv.size(); i++)
			out += "  argv[" + std::to_string(i) + "] = " + argv[i] + "\n";
		return out;
	}
#ifdef __HAIKU__
	if (name == "WriteAttr") return preview_write_attr(input);
	if (name == "IndexAttr") return preview_index_attr(input);
#endif
	return {};
}

// ---------------------------------------------------------------------------
// GuiDiff — structured diff for the GUI chat output
// ---------------------------------------------------------------------------

// Returns a header block followed by per-line diff records, each prefixed
// with '+' (addition), '-' (removal), or ' ' (context space). The header
// itself uses '!' as the sigil so the GUI can colour it distinctly.
// Lines are newline-terminated. Returns empty when the tool carries no diff.
std::string GuiDiff(const std::string& name, const json& input)
{
	if (name == "Edit") {
		const std::string path  = input.value("path",       std::string{});
		const std::string old_s = input.value("old_string", std::string{});
		const std::string new_s = input.value("new_string", std::string{});
		const bool replace_all  = input.value("replace_all", false);

		const std::string content = read_file_all(path);
		if (content.empty() && !std::ifstream(path).is_open())
			return {};

		const size_t count = count_occurrences(content, old_s);
		if (count == 0 || (count > 1 && !replace_all))
			return {};

		// Find match position and line numbers.
		const size_t match_pos = content.find(old_s);
		int old_start_ln = 1;
		for (size_t i = 0; i < match_pos; ++i)
			if (content[i] == '\n') ++old_start_ln;
		const int old_nlines = static_cast<int>(
			std::count(old_s.begin(), old_s.end(), '\n')) + 1;

		// Split the file into before / old / after line vectors.
		std::vector<std::string> before_lines, old_lines_v, after_lines;
		{
			std::istringstream iss(content);
			std::string l;
			int ln = 1;
			while (std::getline(iss, l)) {
				if (ln < old_start_ln)
					before_lines.push_back(l);
				else if (ln < old_start_ln + old_nlines)
					old_lines_v.push_back(l);
				else
					after_lines.push_back(l);
				++ln;
			}
		}
		std::vector<std::string> new_lines_v;
		{
			std::istringstream iss(new_s);
			std::string l;
			while (std::getline(iss, l)) new_lines_v.push_back(l);
			if (!new_s.empty() && new_s.back() != '\n' && new_lines_v.empty())
				new_lines_v.push_back(new_s);
		}

		// Compute context window: 3 lines before and after the change.
		constexpr int kContext = 3;
		const int before_start = std::max(0,
			static_cast<int>(before_lines.size()) - kContext);
		const int after_end = std::min(kContext,
			static_cast<int>(after_lines.size()));

		std::ostringstream out;
		// Header line (sigil '!').
		out << "!Edit " << path << "\n";

		// Before-context.
		for (int i = before_start; i < static_cast<int>(before_lines.size()); ++i)
			out << " " << before_lines[i] << "\n";
		// Removed lines.
		for (const auto& l : old_lines_v)
			out << "-" << l << "\n";
		// Added lines.
		for (const auto& l : new_lines_v)
			out << "+" << l << "\n";
		// After-context.
		for (int i = 0; i < after_end; ++i)
			out << " " << after_lines[i] << "\n";

		return out.str();
	}

	if (name == "Write") {
		const std::string path    = input.value("path",    std::string{});
		const std::string content = input.value("content", std::string{});
		if (path.empty()) return {};

		std::ostringstream out;
		out << "!Write " << path << "\n";
		std::istringstream iss(content);
		std::string l;
		int shown = 0;
		constexpr int kMaxLines = 40;
		while (shown < kMaxLines && std::getline(iss, l)) {
			out << "+" << l << "\n";
			++shown;
		}
		// Count remaining lines.
		int remaining = 0;
		while (std::getline(iss, l)) ++remaining;
		if (remaining > 0)
			out << "!... (" << remaining << " more lines)\n";
		return out.str();
	}

	return {};
}

std::string ArgSummary(const std::string& name, const json& input,
                       size_t maxLen) {
	// Helper: fetch a string field if present, else empty.
	auto str = [&input](const char* key) -> std::string {
		if (input.contains(key) && input[key].is_string())
			return input[key].get<std::string>();
		return {};
	};

	std::string out;
	if (name == "Bash") {
		out = str("command");
	} else if (name == "ReadOnlyShell") {
		out = str("command");
	} else if (name == "TaskStatus") {
		out = str("id");
		if (out.empty()) out = "(all tasks)";
	} else if (name == "Skill") {
		out = str("name");
		if (const std::string a = str("args"); !a.empty()) out += " " + a;
	} else if (name == "Read" || name == "Write" || name == "Edit") {
		out = str("path");
	} else if (name == "Glob") {
		out = str("pattern");
	} else if (name == "Grep") {
		const std::string pat = str("pattern");
		const std::string in  = str("path");
		out = '"' + pat + '"';
		if (!in.empty()) out += " in " + in;
	} else if (name == "Query") {
		out = str("expression");
	} else if (name == "WebFetch") {
		out = str("url");
	} else if (name == "ReadAttr" || name == "WriteAttr"
	        || name == "IndexAttr") {
		out = str("path");
		const std::string attr = str("name");
		if (!attr.empty()) out += out.empty() ? attr : (" [" + attr + "]");
	} else if (name == "Task") {
		out = str("description");
	} else if (name == "StartTask") {
		out = str("description");
		if (const std::string t = str("subagent_type"); !t.empty())
			out = t + ": " + out;
		if (const std::string p = str("person"); !p.empty())
			out = "\xE2\x86\x92 " + p + ": " + out;   // →
	} else if (name == "ScheduleList") {
		out = "(the project schedule)";
	} else if (name == "Schedule") {
		out = str("action");
		if (const std::string t = str("title"); !t.empty())
			out += " " + t;
		if (const std::string e = str("every"); !e.empty())
			out += " (" + e
			     + (str("at").empty() ? std::string()
			                          : " at " + str("at")) + ")";
		if (const std::string p = str("person"); !p.empty())
			out += " \xE2\x86\x92 " + p;              // →
	}

	// Fall back to a compact JSON dump when no field matched.
	if (out.empty()) {
		out = input.dump(-1, ' ', false,
			nlohmann::json::error_handler_t::replace);
	}

	// Collapse newlines to spaces so the summary stays a single logical
	// line. Only clamp the length when a positive maxLen was given; the GUI
	// passes 0 because its tool log can display the whole command.
	for (char& c : out)
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	if (maxLen > 0 && out.size() > maxLen) {
		out.resize(maxLen - 1);
		out += "\xE2\x80\xA6"; // …
	}
	return out;
}

} // namespace tools
