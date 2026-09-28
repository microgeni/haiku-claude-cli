#ifndef HAIKU_CLAUDE_CLI_SUBAGENT_H
#define HAIKU_CLAUDE_CLI_SUBAGENT_H

#include <string>
#include <vector>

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
	// The parent's system prompt. A sub-agent's system prompt is its
	// role body prepended to this, so project memory still applies.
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

// Look up one task by id. `known == false` for an unknown id. Completed
// results stay retrievable for the life of the process — collecting a
// result does not consume it.
Status Get(const std::string& id);

// Every task this process has started, oldest first. Used when
// TaskStatus is called without an id.
std::vector<Status> List();

} // namespace subagent

#endif // HAIKU_CLAUDE_CLI_SUBAGENT_H
