#include "subagent.h"

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "agents.h"
#include "api.h"
#include "output_sink.h"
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
		// Unreachable: the sub-turn is sent with include_tools == false,
		// so no tool_use block can come back. Deny is the safe answer if
		// that ever changes — nobody is present to approve.
		return api::Permission::Deny;
	}
};

// ── Registry ────────────────────────────────────────────────────────────
// Entries are held by shared_ptr so the worker thread always has a valid
// place to write, even if the registry evicts or the process tears down
// around it.
struct Entry {
	std::string       id;
	std::string       label;
	std::atomic<int>  state { static_cast<int>(State::Running) };
	std::mutex        resultLock;
	std::string       result;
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

Status Snapshot(const std::shared_ptr<Entry>& e) {
	Status s;
	s.known = true;
	s.id    = e->id;
	s.label = e->label;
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
{
	fOwned     = std::move(params);
	fPrev      = tl_params;
	tl_params  = &fOwned;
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

	// Composed HERE, on the parent turn's thread: the role-free base is
	// generated from scopes that exist only on this thread.
	const std::string sub_system = SubAgentSystem(agent, params.system_prompt);
	const std::string sub_model =
		agent ? agents::ResolveModel(*agent, params.model) : params.model;

	std::string full_label = label.empty() ? "sub-task" : label;
	if (agent) full_label = agent->name + ": " + full_label;

	// Inherit the parent's sandbox explicitly. The context is
	// thread-local, so a fresh thread sees none and would resolve
	// relative paths against the process cwd — in the GUI that is
	// wherever the app was launched from, not the session's directory.
	tools::Context sub_ctx = tools::CurrentContext();
	// Borrowed and owned by the parent session; a detached task may
	// outlive it, so do not carry the pointer across.
	sub_ctx.todos = nullptr;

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
		entry->id      = "task-" + std::to_string(NextId()++);
		entry->label   = full_label;
		entry->started = std::chrono::steady_clock::now();
		entries.push_back(entry);
	}

	// Detached on purpose. Nothing joins this thread: when the session
	// ends or the user hits Stop, in-flight sub-tasks are abandoned, not
	// waited for. Abandoning is documented behaviour; a join here would
	// turn tab-close into a hang.
	std::thread worker([entry, params, sub_model, sub_system, prompt, sub_ctx]() {
		tools::ScopedContext ctx(sub_ctx);
		DiscardSink sink;

		nlohmann::json messages = nlohmann::json::array(
			{{{"role", "user"}, {"content", prompt}}});

		api::SendResult sub;
		State           final_state = State::Failed;
		std::string     text;
		try {
			sub = api::SendConversation(params.auth, sub_model,
			                            params.max_tokens, messages,
			                            sub_system,
			                            /*include_tools=*/false, &sink);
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

Status Get(const std::string& id)
{
	std::shared_ptr<Entry> found;
	{
		std::lock_guard<std::mutex> g(RegistryLock());
		for (const auto& e : Entries())
			if (e->id == id) { found = e; break; }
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
