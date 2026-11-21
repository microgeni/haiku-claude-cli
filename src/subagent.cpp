#include "subagent.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <map>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#include <unistd.h>

#include "agents.h"
#include "api.h"
#include "board.h"
#include "output_sink.h"
#include "paths.h"
#include "skill_review.h"
#include "skills.h"
#include "tools.h"

namespace subagent {
namespace {

// ── Per-thread spawn parameters ─────────────────────────────────────────
thread_local const SpawnParams* tl_params = nullptr;

// ── A sink that throws everything away ─────────────────────────────────
// A detached sub-turn has no user watching it, and it must not write into
// the parent's sink: that sink belongs to a session which may have moved
// on to another turn, or closed its tab entirely, by the time this thread
// streams. The result is collected via TaskStatus instead.
struct DiscardSink : OutputSink {
	void OnText(const std::string&) override {}
	void OnMeta(const std::string&) override {}
	void OnDiag(const std::string&) override {}
	void OnError(const std::string&) override {}
	void OnToolStatus(const std::string&) override {}
	api::Permission AskPermission(const std::string&, const nlohmann::json&,
	                              std::string*) override {
		// Nobody is present to approve anything. The sub-agent's own loop
		// (RunToolLoop) never asks: it only ever runs read-only tools,
		// which need no permission. Deny is the answer if that changes.
		return api::Permission::Deny;
	}
};

// ── The tools a background sub-agent may use ───────────────────────────
// Read-only ones only, which is what lets StartTask stay IsReadOnly() —
// usable in Plan Mode and without a prompt — while its sub-agent can
// actually look at things. Before this the sub-turn had NO tools, and a
// sub-agent asked to check a bench could only imagine the answer (one
// "ran" `ls` and invented the listing, 2026-09-29). Every entry must be
// IsReadOnly() and prompt-free; RunToolLoop checks both again at run
// time. No Task/StartTask/TaskStatus (no recursion), no Ask/Assign (a
// detached thread is nobody's turn), no Todo* (the parent's list is
// deliberately not carried across).
const char* const kSubAgentTools[] = {
	"Read", "Glob", "Grep", "ReadOnlyShell", "WebFetch", "WebSearch",
	"Skill", "Query", "ReadAttr",
};

// The sub-agent's tools: kSubAgentTools, narrowed by the role's allow-list
// when the role has one (its own role for a subagent_type, else the
// caller's), so StartTask never widens what a role may use.
std::vector<std::string> SubAgentTools(const agents::Agent* agent,
                                       const std::vector<std::string>& parent)
{
	const std::vector<std::string> limit =
		agent != nullptr ? agents::ToolAllowList(*agent) : parent;
	auto lower = [](std::string s) {
		for (char& c : s)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return s;
	};
	std::vector<std::string> out;
	for (const char* t : kSubAgentTools) {
		if (!tools::IsReadOnly(t) || tools::RequiresPermission(t)) continue;
		bool ok = limit.empty();
		for (const std::string& l : limit)
			if (lower(l) == lower(t)) { ok = true; break; }
		if (ok) out.push_back(t);
	}
	return out;
}

// What the sub-agent is told about working in the background.
std::string BackgroundNote(const std::vector<std::string>& tools)
{
	std::string list;
	for (const std::string& t : tools) list += (list.empty() ? "" : ", ") + t;
	return "You are a background sub-agent. Nobody watches you work; your "
	       "final message is your whole report, collected later by whoever "
	       "started you. "
	       + (tools.empty()
	          ? std::string("You have no tools, so you cannot look anything "
	                        "up: answer from what you were given, and say "
	                        "plainly what you could not check. ")
	          : "Your tools are read-only: " + list + ". You cannot write or "
	            "edit files, run arbitrary commands, or ask colleagues; if "
	            "the job needs that, say what should be done and by whom. ")
	       + "Never state a command's output, a file's contents or a "
	         "result you did not get from a tool in this conversation. If "
	         "you could not verify something, say so.";
}

// A tool loop for a detached sub-turn. Deliberately not api::SendWithTools:
// that one is the foreground turn's — it flushes the terminal's input and
// installs the process-wide Esc guard, which a background thread must
// never do in the CLI. Runs only tools in `allowed`, each re-checked as
// read-only and prompt-free. `trail` gets one line per tool call, so the
// caller can audit what the report rests on.
//
// `writer` is the single, narrow exception to read-only: when it handles
// a call it returns true and the read-only checks are skipped. It exists
// for the post-turn skill review, whose entire purpose is to write a
// SKILL.md; nothing else passes one, and a null `writer` leaves this loop
// exactly as read-only as it has always been.
using ToolWriter = std::function<bool(const std::string& name,
                                      const nlohmann::json& input,
                                      tools::ToolResult& out)>;

api::SendResult RunToolLoop(const SpawnParams& params, const std::string& model,
                            const std::string& system,
                            const std::vector<std::string>& allowed,
                            nlohmann::json& messages, OutputSink& sink,
                            std::vector<std::string>& trail,
                            const ToolWriter& writer = nullptr)
{
	constexpr int kMaxRounds = 30;
	api::SendResult total;
	for (int round = 0; ; ++round) {
		// The last round is sent without tools, so the model must answer
		// with what it has rather than be cut off mid-investigation.
		const bool offerTools = !allowed.empty() && round < kMaxRounds;
		api::SendResult r = api::SendConversation(params.auth, model,
			params.max_tokens, messages, system, offerTools, &sink);
		total.input_tokens  += r.input_tokens;
		total.output_tokens += r.output_tokens;
		total.assistant_text = r.assistant_text;
		total.stop_reason    = r.stop_reason;
		total.exit_code      = r.exit_code;
		if (r.exit_code != 0) return total;

		messages.push_back({{"role", "assistant"}, {"content", r.content_blocks}});
		if (r.stop_reason != "tool_use" || !offerTools) return total;

		nlohmann::json results = nlohmann::json::array();
		for (const auto& block : r.content_blocks) {
			if (block.value("type", "") != "tool_use") continue;
			const std::string name  = block.value("name", std::string{});
			const nlohmann::json in = block.value("input", nlohmann::json::object());
			tools::ToolResult res;
			const bool listed = std::find(allowed.begin(), allowed.end(), name)
			                    != allowed.end();
			if (writer && listed && writer(name, in, res)) {
				// Handled by the caller's one permitted writer.
			} else if (!listed || !tools::IsReadOnly(name)
			    || tools::RequiresPermission(name)) {
				res = {"error: `" + name + "` is not available to a background "
				       "sub-agent (read-only tools only).", true};
			} else {
				try {
					res = tools::Run(name, in);
				} catch (const std::exception& e) {
					res = {std::string("error: ") + e.what(), true};
				}
			}
			std::string line = name;
			const std::string args = tools::ArgSummary(name, in, 70);
			if (!args.empty()) line += " " + args;
			line += res.is_error ? "  -> error" : "";
			trail.push_back(line);
			results.push_back({
				{"type",        "tool_result"},
				{"tool_use_id", block.value("id", std::string{})},
				{"content",     res.content.empty() ? "(no output)" : res.content},
				{"is_error",    res.is_error},
			});
		}
		messages.push_back({{"role", "user"}, {"content", results}});
	}
}

// ── Registry ────────────────────────────────────────────────────────────
// Entries are held by shared_ptr so the worker thread always has a valid
// place to write, even if the registry evicts or the process tears down
// around it.
struct Entry {
	std::string       id;
	// This process's running counter, whatever shape `id` takes. A
	// board-unique id ends in it, and so does the short "task-N" alias.
	int               seq = 0;
	std::string       label;
	std::atomic<int>  state { static_cast<int>(State::Running) };
	std::mutex        resultLock;
	std::string       result;
	// The board card this task is recorded on, "" if none. Written once at
	// Begin time and only read afterwards, so it needs no lock.
	std::string       card;
	int               input_tokens  = 0;
	int               output_tokens = 0;
	std::chrono::steady_clock::time_point started;
	std::atomic<double> elapsed { 0.0 };
};

// Runaway guard. A model that loops on StartTask would otherwise spend
// tokens without bound and without anybody watching, which is the one
// genuinely new risk this tool introduces over Task.
constexpr size_t kMaxConcurrent = 8;
// Completed entries are kept so a result can be re-read, but not forever.
constexpr size_t kMaxEntries    = 256;

std::mutex& RegistryLock() {
	static std::mutex lock;
	return lock;
}

// Insertion-ordered: the id counter increases, and ids sort lexically
// only up to 9, so keep an explicit order vector.
std::vector<std::shared_ptr<Entry>>& Entries() {
	static std::vector<std::shared_ptr<Entry>> entries;
	return entries;
}

int& NextId() {
	static int next = 1;
	return next;
}

// A short random tag that tells this process's board-unique ids from every
// other process's. The counter alone restarts at 1 in each process, so two
// sessions or a restart would each mint a "task-1" and put two cards of
// that name on one board.
//
// 32 bits drawn from the OS entropy source, mixed with the pid and the
// clock so a weak random_device still differs between processes started in
// the same instant. At 32 bits a board shared by a thousand sessions has
// roughly a one in ten thousand chance of any two sharing a tag; the
// counter then has to match as well to collide. Regenerated if the pid
// changed, so a fork()ed child never inherits its parent's tag and
// counter into the same ids. Called with the registry lock held.
std::string SessionTag() {
	static std::string tag;
	static pid_t       tagPid = -1;
	const pid_t pid = getpid();
	if (tag.empty() || tagPid != pid) {
		std::random_device rd;
		uint64_t x = (static_cast<uint64_t>(rd()) << 32) ^ rd();
		x ^= static_cast<uint64_t>(std::chrono::system_clock::now()
		         .time_since_epoch().count());
		x ^= static_cast<uint64_t>(pid) * 0x9E3779B97F4A7C15ull;
		// splitmix64 finaliser: spread every input bit across the output.
		x += 0x9E3779B97F4A7C15ull;
		x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
		x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
		x ^= x >> 31;
		char buf[16];
		snprintf(buf, sizeof(buf), "%08x", static_cast<unsigned>(x & 0xFFFFFFFFu));
		tag    = buf;
		tagPid = pid;
	}
	return tag;
}

// The entry for `id`, or null. Caller holds the registry lock.
//
// An exact match wins. Failing that, the short "task-N" form — what
// StartTask used to return, and what any older transcript or habit still
// holds — reaches the entry of this process whose counter is N. N is
// unique within the process, so the alias is never ambiguous; it simply
// cannot reach another process's task, which it never could.
std::shared_ptr<Entry> FindLocked(const std::string& id) {
	for (const auto& e : Entries())
		if (e->id == id) return e;

	static const char kPrefix[] = "task-";
	const size_t plen = sizeof(kPrefix) - 1;
	if (id.size() <= plen || id.compare(0, plen, kPrefix) != 0) return nullptr;
	int seq = 0;
	for (size_t i = plen; i < id.size(); ++i) {
		if (id[i] < '0' || id[i] > '9' || seq > 100000000) return nullptr;
		seq = seq * 10 + (id[i] - '0');
	}
	for (const auto& e : Entries())
		if (e->seq == seq) return e;
	return nullptr;
}

Status Snapshot(const std::shared_ptr<Entry>& e) {
	Status s;
	s.known = true;
	s.id    = e->id;
	s.label = e->label;
	s.card  = e->card;
	s.state = static_cast<State>(e->state.load());
	{
		std::lock_guard<std::mutex> g(e->resultLock);
		s.result        = e->result;
		s.input_tokens  = e->input_tokens;
		s.output_tokens = e->output_tokens;
	}
	s.elapsed_seconds = s.state == State::Running
	                  ? std::chrono::duration<double>(
	                        std::chrono::steady_clock::now() - e->started).count()
	                  : e->elapsed.load();
	return s;
}

}  // namespace

namespace {
thread_local const std::function<std::string()>* tl_inherit = nullptr;
}

ScopedInheritedSystem::ScopedInheritedSystem(std::function<std::string()> compose)
	:
	fOwned(std::move(compose)),
	fPrev(tl_inherit)
{
	tl_inherit = &fOwned;
}

ScopedInheritedSystem::~ScopedInheritedSystem()
{
	tl_inherit = fPrev;
}

std::string InheritedSystem(const std::string& turnSystem)
{
	return (tl_inherit != nullptr && *tl_inherit) ? (*tl_inherit)() : turnSystem;
}

std::string SubAgentSystem(const agents::Agent* agent,
                           const std::string& turnSystem)
{
	const std::string base = InheritedSystem(turnSystem);
	if (agent == nullptr || agent->prompt.empty()) return base;
	return agent->prompt + (base.empty() ? "" : "\n\n" + base);
}

ScopedSpawnParams::ScopedSpawnParams(SpawnParams params)
	:
	// fPrev is initialised from the thread-local before the body repoints
	// it, so the previous params are still the ones captured here.
	fOwned(std::move(params)),
	fPrev(tl_params)
{
	tl_params = &fOwned;
}

ScopedSpawnParams::~ScopedSpawnParams()
{
	tl_params = fPrev;
}

bool CanSpawn()
{
	return tl_params != nullptr
	    && tl_params->auth.kind != config::AuthKind::None;
}

namespace {

// Reserve a registry slot, applying the running/total limits. Null and
// *error on refusal.
//
// `boardUnique` picks the id's shape. A task with a card gets
// "task-<tag>-<n>", unique across the board; every other task keeps the
// plain "task-<n>" it always had, since nothing outside this process can
// see it and there is nothing for it to collide with.
std::shared_ptr<Entry> NewEntry(const std::string& full_label, std::string* error,
                                bool boardUnique = false)
{
	auto fail = [error](const std::string& msg) -> std::shared_ptr<Entry> {
		if (error) *error = msg;
		return nullptr;
	};
	std::shared_ptr<Entry> entry;
	{
		std::lock_guard<std::mutex> g(RegistryLock());
		auto& entries = Entries();

		size_t running = 0;
		for (const auto& e : entries)
			if (static_cast<State>(e->state.load()) == State::Running) running++;
		if (running >= kMaxConcurrent) {
			return fail("StartTask refused: " + std::to_string(running)
			          + " sub-tasks are already running (limit "
			          + std::to_string(kMaxConcurrent)
			          + "). Collect them with TaskStatus first.");
		}

		// Drop the oldest *completed* entries when the table is full;
		// never drop a running one, its thread is still writing to it.
		while (entries.size() >= kMaxEntries) {
			auto it = entries.begin();
			for (; it != entries.end(); ++it)
				if (static_cast<State>((*it)->state.load()) != State::Running) break;
			if (it == entries.end()) break;
			entries.erase(it);
		}

		entry          = std::make_shared<Entry>();
		entry->seq     = NextId()++;
		entry->id      = boardUnique
			? "task-" + SessionTag() + "-" + std::to_string(entry->seq)
			: "task-" + std::to_string(entry->seq);
		entry->label   = full_label;
		entry->started = std::chrono::steady_clock::now();
		entries.push_back(entry);
	}
	return entry;
}

}  // namespace

std::string Begin(const std::string& label, std::string* error)
{
	const std::shared_ptr<Entry> e = NewEntry(label, error);
	return e ? e->id : std::string();
}

std::string BeginOnBoard(const std::string& label,
                         const std::string& projectRoot,
                         const std::string& request,
                         const std::string& assignee,
                         const std::string& from,
                         std::string* error)
{
	// The registry slot first: if the run limit refuses the task there is
	// nothing to record, and a card for work that never started would be a
	// lie on the board.
	// The id is minted first because the card is written with it: it has to
	// name its task from the first moment, before the task finishes.
	const std::shared_ptr<Entry> e = NewEntry(label, error, true);
	if (!e) return {};

	// Already in progress when the card appears — the work is about to
	// start, and a board that showed "To do" for it would be wrong from
	// the first moment. A board that cannot be written costs the record,
	// not the work.
	if (!projectRoot.empty() && !request.empty()) {
		e->card = board::Post(projectRoot, request, assignee, from,
		                      board::Status::Doing, e->id);
	}
	return e->id;
}

void Complete(const std::string& id, bool ok, const std::string& result)
{
	std::shared_ptr<Entry> found;
	{
		std::lock_guard<std::mutex> g(RegistryLock());
		found = FindLocked(id);
	}
	if (!found) return;   // evicted — only possible once no longer running
	{
		std::lock_guard<std::mutex> g(found->resultLock);
		found->result = result;
	}
	found->elapsed.store(std::chrono::duration<double>(
		std::chrono::steady_clock::now() - found->started).count());

	// Close the card before publishing the state. A caller that sees a
	// terminal state and then reads the board must not find the card still
	// marked in progress.
	//
	// Failure is Blocked with the reason under "---- failed ----", never a
	// Done note: a task that failed, was refused or was killed must not
	// read as done to anyone skimming the board.
	if (!found->card.empty()) {
		if (ok) board::SetDone(found->card, result);
		else    board::SetFailed(found->card, result);
	}

	found->state.store(static_cast<int>(ok ? State::Done : State::Failed));
}

std::string Start(const std::string& label, const std::string& prompt,
                  const std::string& subagent_type, std::string* error)
{
	auto fail = [error](const std::string& msg) -> std::string {
		if (error) *error = msg;
		return {};
	};

	if (!CanSpawn()) {
		return fail("StartTask is not available here: no active turn "
		            "context to inherit credentials from.");
	}
	if (prompt.empty())
		return fail("StartTask requires a `prompt` argument");

	// Resolve the role exactly as the blocking Task tool does, so the two
	// agree on what a subagent_type means.
	const agents::Agent* agent =
		subagent_type.empty() ? nullptr : agents::Find(subagent_type);
	if (!subagent_type.empty() && agent == nullptr) {
		return fail("StartTask: no such subagent_type `" + subagent_type
		            + "`. Omit it for a generic sub-agent.");
	}

	const SpawnParams params = *tl_params;   // copy before we leave the thread

	// Inherit the parent's sandbox explicitly. The context is
	// thread-local, so a fresh thread sees none and would resolve
	// relative paths against the process cwd — in the GUI that is
	// wherever the app was launched from, not the session's directory.
	tools::Context sub_ctx = tools::CurrentContext();
	// Borrowed and owned by the parent session; a detached task may
	// outlive it, so do not carry the pointer across.
	sub_ctx.todos = nullptr;
	// Read-only tools, within the role's own allow-list. The list is
	// never left empty — empty means "everything" to ToolAllowed().
	const std::vector<std::string> sub_tools =
		SubAgentTools(agent, sub_ctx.allowedTools);
	sub_ctx.allowedTools = sub_tools.empty()
		? std::vector<std::string>{ "(none)" } : sub_tools;

	// Composed HERE, on the parent turn's thread: the role-free base is
	// generated from scopes that exist only on this thread.
	const std::string sub_system = SubAgentSystem(agent, params.system_prompt)
		+ "\n\n" + BackgroundNote(sub_tools);
	const std::string sub_model =
		agent ? agents::ResolveModel(*agent, params.model) : params.model;

	std::string full_label = label.empty() ? "sub-task" : label;
	if (agent) full_label = agent->name + ": " + full_label;

	std::string refusal;
	std::shared_ptr<Entry> entry = NewEntry(full_label, &refusal);
	if (!entry) return fail(refusal);

	// Detached on purpose. Nothing joins this thread: when the session
	// ends or the user hits Stop, in-flight sub-tasks are abandoned, not
	// waited for. Abandoning is documented behaviour; a join here would
	// turn tab-close into a hang.
	// The caller's registry and skills, so a Skill the sub-agent loads
	// resolves against the same project. Plain snapshots: safe to carry.
	const agents::RegistryPtr registry = agents::Current();
	std::thread worker([entry, params, sub_model, sub_system, prompt, sub_ctx,
	                    sub_tools, registry]() {
		tools::ScopedContext ctx(sub_ctx);
		agents::ScopedRegistry agentScope(registry);
		// Plan mode for the whole sub-turn: tool definitions are filtered
		// to read-only ones, and a Skill's !`cmd` lines are not executed.
		api::ScopedPlanMode plan(true);
		// A flag of its own: Esc or Stop in the parent must not reach a
		// thread that was deliberately detached from it, nor this one's
		// state leak into theirs.
		std::atomic<bool> cancel { false };
		api::ScopedCancelFlag cancelScope(&cancel);
		DiscardSink sink;

		nlohmann::json messages = nlohmann::json::array(
			{{{"role", "user"}, {"content", prompt}}});

		api::SendResult sub;
		State           final_state = State::Failed;
		std::string     text;
		std::vector<std::string> trail;
		try {
			sub = RunToolLoop(params, sub_model, sub_system, sub_tools,
			                  messages, sink, trail);
			if (sub.exit_code != 0) {
				text = "error: sub-agent failed";
			} else if (sub.assistant_text.find_first_not_of(" \t\r\n\f\v")
			           == std::string::npos) {
				text        = "(sub-agent returned no output)";
				final_state = State::Done;
			} else {
				text        = sub.assistant_text;
				final_state = State::Done;
			}
		} catch (const std::exception& ex) {
			text = std::string("error: sub-agent threw: ") + ex.what();
		} catch (...) {
			text = "error: sub-agent threw an unknown exception";
		}

		// What the report rests on, so whoever collects it can tell a
		// checked answer from an unchecked one.
		if (trail.empty()) {
			text += "\n\n[tools used: none]";
		} else {
			text += "\n\n[tools used: " + std::to_string(trail.size()) + "]";
			for (const std::string& t : trail) text += "\n  " + t;
		}
		{
			std::lock_guard<std::mutex> g(entry->resultLock);
			entry->result        = text;
			entry->input_tokens  = sub.input_tokens;
			entry->output_tokens = sub.output_tokens;
		}
		entry->elapsed.store(std::chrono::duration<double>(
			std::chrono::steady_clock::now() - entry->started).count());
		// Published last: a reader that sees a terminal state is
		// guaranteed to see the result written above it.
		entry->state.store(static_cast<int>(final_state));
	});
	worker.detach();

	return entry->id;
}

std::string StartSkillReview(const nlohmann::json& transcript,
                             std::string* error)
{
	auto fail = [error](const std::string& msg) -> std::string {
		if (error) *error = msg;
		return {};
	};

	if (!CanSpawn())
		return fail("no turn context to inherit credentials from");
	if (!transcript.is_array() || transcript.empty())
		return fail("no transcript to review");

	const SpawnParams params = *tl_params;

	// Everything the review needs about WHERE to write is resolved here,
	// on the turn's own thread, while the thread-locals that answer it are
	// still installed. A detached thread has none of them.
	tools::Context sub_ctx = tools::CurrentContext();
	sub_ctx.todos = nullptr;

	// The project's own library when the session has a project, else the
	// user's. A review that cannot locate a library still runs — it may
	// have nothing to save, and reporting that is cheaper than deciding
	// here that it would have.
	const std::string skillsDir = !sub_ctx.workingDir.empty()
		? skills::SkillsDirFor(sub_ctx.workingDir)
		: paths::ProjectSkillsDir();
	const std::string role = skills::CurrentRole();

	// Read-only investigation plus the one writer. The review needs Skill
	// to re-read a procedure before correcting it, which is the whole of
	// preference order step 1.
	std::vector<std::string> review_tools = SubAgentTools(nullptr,
		sub_ctx.allowedTools);
	review_tools.push_back("WriteSkill");
	sub_ctx.allowedTools = review_tools;

	// Role-free: a review is nobody's persona. It builds on the same base
	// a sub-agent does, so project memory and user instructions are in
	// scope but the caller's identity is not.
	const std::string review_system = SubAgentSystem(nullptr, params.system_prompt)
		+ "\n\nYou are reviewing a finished conversation in the background. "
		  "Nobody reads your reply except a log. Your tools are read-only "
		  "apart from WriteSkill, which is how you record what you learned.";

	std::string refusal;
	std::shared_ptr<Entry> entry = NewEntry("skill review", &refusal);
	if (!entry) return fail(refusal);

	const agents::RegistryPtr    registry = agents::Current();
	const skills::SnapshotPtr    skillSet = skills::ForProject(sub_ctx.workingDir);
	const nlohmann::json         convo    = transcript;   // copy, see header

	std::thread worker([entry, params, review_system, review_tools, sub_ctx,
	                    registry, skillSet, convo, skillsDir, role]() {
		tools::ScopedContext  ctx(sub_ctx);
		agents::ScopedRegistry agentScope(registry);
		skills::ScopedSkills   skillScope(skillSet);
		// Plan mode, exactly as for any other sub-agent: the read-only
		// tools stay read-only and a Skill's !`cmd` lines are not run.
		// WriteSkill is handled by the writer below, which plan mode does
		// not reach — recording a procedure is the one thing this turn is
		// for, and it is why this is not a StartTask.
		api::ScopedPlanMode plan(true);
		std::atomic<bool> cancel { false };
		api::ScopedCancelFlag cancelScope(&cancel);
		DiscardSink sink;

		// The one permitted mutation. Deliberately implemented here
		// rather than via tools::SetSkillHook, which the GUI installs
		// against a thread-local session this thread does not have.
		int written = 0;
		const ToolWriter writer =
			[&written, skillsDir, role](const std::string& name,
			                            const nlohmann::json& in,
			                            tools::ToolResult& out) -> bool {
				if (name != "WriteSkill") return false;
				const std::string sname = in.value("name",        std::string{});
				const std::string desc  = in.value("description", std::string{});
				const std::string body  = in.value("body",        std::string{});
				const bool        shared = in.value("shared",     false);
				if (sname.empty() || desc.empty() || body.empty()) {
					out = {"error: WriteSkill requires `name`, `description` "
					       "and `body`", true};
					return true;
				}
				const std::vector<skills::Finding> findings
					= skills::Validate(sname, desc, body);
				if (skills::HasBlocking(findings)) {
					out = {"error: this skill was not written:\n"
					       + skills::FormatFindings(findings), true};
					return true;
				}
				if (skillsDir.empty()) {
					out = {"error: this session has no skill library to write "
					       "to", true};
					return true;
				}
				const std::string scope = shared ? std::string() : role;
				const std::string path
					= skills::Save(skillsDir, sname, desc, scope, body);
				if (path.empty()) {
					out = {"error: could not write the skill to " + skillsDir,
					       true};
					return true;
				}
				++written;
				std::string msg = "Saved " + path + ".";
				if (!findings.empty())
					msg += "\n\nAlso worth fixing:\n"
					     + skills::FormatFindings(findings);
				out = {msg, false};
				return true;
			};

		// The finished conversation, then the instruction. The review
		// reads the transcript as its own history, which is what lets it
		// see the wrong turns and not just the conclusion.
		nlohmann::json messages = convo;
		messages.push_back({{"role", "user"},
		                    {"content", skill_review::BuildPrompt()}});

		api::SendResult sub;
		State           final_state = State::Failed;
		std::string     text;
		std::vector<std::string> trail;
		try {
			sub = RunToolLoop(params, params.model, review_system, review_tools,
			                  messages, sink, trail, writer);
			if (sub.exit_code != 0) {
				text = "error: skill review failed";
			} else {
				text = sub.assistant_text.empty()
					? "(skill review returned no output)" : sub.assistant_text;
				final_state = State::Done;
			}
		} catch (const std::exception& ex) {
			text = std::string("error: skill review threw: ") + ex.what();
		} catch (...) {
			text = "error: skill review threw an unknown exception";
		}

		// Logged rather than shown. The turn is over and the user has
		// moved on; a skill appearing in the library is the visible
		// outcome, and `/skills` is where it shows up.
		config::LogLine("skill review: " + std::to_string(written)
			+ " skill(s) written, " + std::to_string(trail.size())
			+ " tool call(s), " + std::to_string(sub.input_tokens) + " in / "
			+ std::to_string(sub.output_tokens) + " out tokens");

		if (written > 0) {
			// Republish so the new skill is live for the next turn without
			// a restart.
			skills::Load(paths::UserSkillsDir(), skillsDir);
		}

		{
			std::lock_guard<std::mutex> g(entry->resultLock);
			entry->result        = text;
			entry->input_tokens  = sub.input_tokens;
			entry->output_tokens = sub.output_tokens;
		}
		entry->elapsed.store(std::chrono::duration<double>(
			std::chrono::steady_clock::now() - entry->started).count());
		entry->state.store(static_cast<int>(final_state));
	});
	worker.detach();

	return entry->id;
}

Status Get(const std::string& id)
{
	std::shared_ptr<Entry> found;
	{
		std::lock_guard<std::mutex> g(RegistryLock());
		found = FindLocked(id);
	}
	if (!found) return {};
	return Snapshot(found);
}

std::vector<Status> List()
{
	std::vector<std::shared_ptr<Entry>> copy;
	{
		std::lock_guard<std::mutex> g(RegistryLock());
		copy = Entries();
	}
	std::vector<Status> out;
	out.reserve(copy.size());
	for (const auto& e : copy) out.push_back(Snapshot(e));
	return out;
}

} // namespace subagent
