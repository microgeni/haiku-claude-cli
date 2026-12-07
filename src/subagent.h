#ifndef HAIKU_CLAUDE_CLI_SUBAGENT_H
#define HAIKU_CLAUDE_CLI_SUBAGENT_H

#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agents.h"
#include "config.h"

// Detached sub-agent turns — the machinery behind the StartTask and
// TaskStatus tools.
//
// ── Why this is not in api.cpp ──────────────────────────────────────────
// The blocking `Task` tool is implemented inline in the SendWithTools
// loop (api.cpp): it can simply call SendConversation and wait, because
// stalling the parent turn is exactly what it is for. StartTask cannot
// do that — not blocking the loop is the whole point — so the sub-turn
// machinery has to live somewhere a worker thread can call it. That is
// here. `Task` is deliberately left untouched.
//
// ── Why the parameters are thread-local ────────────────────────────────
// Running a sub-turn needs auth, model, max_tokens and the system
// prompt. Those belong to whoever is driving a turn, and in the GUI
// several sessions drive turns concurrently in different tabs with
// different models. A process-wide global would let one tab's StartTask
// run with another tab's model and system prompt.
//
// So the parameters are installed per-thread by ScopedSpawnParams, in
// the same shape and for the same reason as tools::ScopedContext. It is
// installed by api::SendWithTools itself, which is the one place both
// front-ends funnel through — so CLI and GUI both get StartTask with no
// front-end code at all. (Contrast Ask/Assign/Report/WriteSkill, which
// are GUI-only precisely because their hooks are installed in the GUI.)
namespace subagent {

struct SpawnParams {
	config::Auth auth;
	std::string  model;
	int          max_tokens = 4096;
	// The turn's system prompt. What a sub-agent actually builds on is
	// InheritedSystem(system_prompt) — see "What a sub-agent inherits".
	// Named `system_prompt`, not `system`: flawfinder pattern-matches a
	// bare `system` identifier as the CWE-78 shell call and reports a
	// false positive on every use.
	std::string  system_prompt;
};

// Installs spawn parameters for the calling thread for its lifetime,
// restoring the previous ones on destruction so nested turns nest.
class ScopedSpawnParams {
public:
	explicit ScopedSpawnParams(SpawnParams params);
	~ScopedSpawnParams();
	ScopedSpawnParams(const ScopedSpawnParams&)            = delete;
	ScopedSpawnParams& operator=(const ScopedSpawnParams&) = delete;

private:
	SpawnParams        fOwned;
	const SpawnParams* fPrev = nullptr;
};

// ── What a sub-agent inherits ─────────────────────────────────────────
// A turn's own system prompt is the WRONG thing to hand a sub-agent in
// the GUI: there it opens with the caller's identity and persona ("Your
// name is Olof. You are the scrum master on this team… answer as
// yourself"). Prepending a developer role to that told the sub-agent it
// was the developer and then the scrum master — and a sub-agent with no
// subagent_type was simply the scrum master again.
//
// So a session installs, for its turn, a way to compose the ROLE-FREE
// base — project memory and the user's own instructions, no identity, no
// persona — and Task and StartTask put the sub-agent's own role on top of
// that. A generator rather than a string: it runs only when a sub-agent
// is actually started, on the turn's thread, where the project's
// registry and skills are installed. Nothing installed (the CLI, which
// has no personas) = the turn's system prompt, unchanged.
class ScopedInheritedSystem {
public:
	explicit ScopedInheritedSystem(std::function<std::string()> compose);
	~ScopedInheritedSystem();
	ScopedInheritedSystem(const ScopedInheritedSystem&)            = delete;
	ScopedInheritedSystem& operator=(const ScopedInheritedSystem&) = delete;

private:
	std::function<std::string()>        fOwned;
	const std::function<std::string()>* fPrev = nullptr;
};

// The system prompt a sub-agent started on this thread builds on: the
// installed role-free base if there is one, else `turnSystem`.
std::string InheritedSystem(const std::string& turnSystem);

// The full system prompt for a sub-agent: `agent`'s role prompt (if any)
// followed by the inherited base. Shared by Task and StartTask so the two
// cannot drift apart again.
std::string SubAgentSystem(const agents::Agent* agent,
                           const std::string& turnSystem);

// True when the calling thread can spawn — i.e. a ScopedSpawnParams is
// installed and carries usable credentials. StartTask refuses with a
// clear message rather than spawning a turn that would 401.
bool CanSpawn();

enum class State {
	Running,   // the sub-turn is in flight
	Done,      // finished, `result` holds the assistant text
	Failed,    // finished, `result` holds the error
};

struct Status {
	bool        known = false;   // false = no such id
	State       state = State::Running;
	std::string id;
	std::string label;
	std::string result;
	// The board card this task is recorded on, "" if it has none (a
	// sub-agent, or a session with no project directory). Closed by
	// Complete. TaskStatus reports it, so an id leads to its card.
	std::string card;
	int         input_tokens  = 0;
	int         output_tokens = 0;
	double      elapsed_seconds = 0;
};

// Spawn a detached sub-turn and return its id immediately. On refusal
// returns an empty string and fills *error (may be null).
//
// The sub-turn inherits a *copy* of the calling thread's tools::Context
// — explicitly, because the context is thread-local and a new thread
// would otherwise start with an empty one, i.e. sandboxed to the process
// cwd instead of the session's working directory. Context::todos is
// borrowed and owned by the parent session, so it is deliberately NOT
// carried over: a detached task can outlive its parent.
std::string Start(const std::string& label,
                  const std::string& prompt,
                  const std::string& subagent_type,
                  std::string* error);

// A task that runs somewhere else — a colleague's conversation, via
// StartTask's `person` — but is collected like any other: Begin reserves
// an id (same limits as Start; "" and *error on refusal), and whoever runs
// the work calls Complete exactly once when it ends.
std::string Begin(const std::string& label, std::string* error);

// Begin, plus a visible record of the work on a project's board.
//
// ── Why the board is passed in, not looked up ─────────────────────────
// The registry is process-wide and the GUI has many project windows open
// at once. A card has to land on the board of the project whose session
// made the call — so `projectRoot` comes from the CALLING session, on the
// calling thread, and is never derived from whichever window happens to
// be in front. A StartTask from a WebPositive2 tab files its card under
// WebPositive2 even while another project's window has focus.
//
// The card is written BEFORE the work starts and in the Doing state, so a
// board read at any point while the task runs shows it. Complete() closes
// it: the reply under "---- done ----", or the reason under
// "---- failed ----" for a task that failed, was refused or was killed.
//
// ── The id ────────────────────────────────────────────────────────────
// A task with a card is given a board-unique id, "task-<tag>-<n>": <n> is
// this process's counter and <tag> is a random per-process tag, so a card
// from another session or an earlier run of this one cannot share it. The
// id is written into the card (claude:task_id, and a "Task: <id>" body
// line) before the work starts, so the card and its TaskStatus entry match
// by id rather than by assignee and time. A caller holding only the old
// short "task-<n>" can still use it with Get() and TaskStatus. Tasks
// without a card (Start, Begin) keep the plain "task-<n>".
//
// An empty `projectRoot`, or a board that cannot be written, is not an
// error: the task still starts and simply has no card. Losing the record
// is better than refusing the work, and a session with no project
// directory has nowhere to put one.
std::string BeginOnBoard(const std::string& label,
                         const std::string& projectRoot,
                         const std::string& request,
                         const std::string& assignee,
                         const std::string& from,
                         std::string* error);

// Finish a task begun by Begin/BeginOnBoard. Called exactly once by
// whoever ran the work; closes the board card if it has one.
void Complete(const std::string& id, bool ok, const std::string& result);

// ── The post-turn skill review ────────────────────────────────────────
// Spawn a detached review of a finished conversation, which may record
// what it learned in the skill library. See skill_review.h for why this
// is a separate pass and what it costs.
//
// `transcript` is the completed turn's message array; the review reads it
// and nothing else. A copy is taken — the caller's array is free to be
// mutated or destroyed the moment this returns.
//
// ── Why this is not just Start() ──────────────────────────────────────
// A review that cannot write is pointless, and Start()'s sub-agents are
// read-only by construction — that is what lets StartTask stay
// IsReadOnly(). So the review gets read-only tools PLUS exactly one
// writer, WriteSkill, handled inside this module against a skills
// directory and role captured on the calling thread. It deliberately
// does NOT go through tools::SetSkillHook: that hook is installed by the
// GUI and resolves the writing session from a thread-local, which a
// detached review thread does not have. Writing a SKILL.md is the only
// mutation the review can perform; Write, Edit and Bash are refused to
// it exactly as they are to any other sub-agent.
//
// Returns the task id (collectable with TaskStatus like any other), or
// "" with *error set when no review was started — no credentials, no
// transcript, or the concurrency cap reached.
std::string StartSkillReview(const nlohmann::json& transcript,
                             std::string* error);

// Look up one task by id. `known == false` for an unknown id. Completed
// results stay retrievable for the life of the process — collecting a
// result does not consume it.
//
// Accepts the id StartTask returned, and also the short "task-N" form for
// a task of THIS process (see BeginOnBoard on why a card's id is longer).
Status Get(const std::string& id);

// Every task this process has started, oldest first. Used when
// TaskStatus is called without an id.
std::vector<Status> List();

} // namespace subagent

#endif // HAIKU_CLAUDE_CLI_SUBAGENT_H
