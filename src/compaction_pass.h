#ifndef HAIKU_CLAUDE_CLI_COMPACTION_PASS_H
#define HAIKU_CLAUDE_CLI_COMPACTION_PASS_H

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "config.h"
#include "prepared_compaction.h"

// Runs the background summarisation pass that makes prepared compaction
// possible, and owns the state shared between that pass and the session
// loop. The policy and splice rules it applies live in
// prepared_compaction.h, which stays dependency-free so it can be unit
// tested; this module is where the thread and the API call go.
//
// It is a separate translation unit from session.cpp on purpose.
// tests/local_worker_test.sh asserts that session.cpp contains no
// std::thread, guarding the removal of an older async turn worker: a turn
// must run synchronously there. A background compaction is not a turn, but
// the guard is a blunt grep and its intent — keep the session loop
// single-threaded and easy to follow — is worth preserving, so the thread
// lives here instead.
namespace compaction_pass {

// Shared between the session loop and a detached pass. Held by shared_ptr
// because the pass outliving the loop is normal: the session can end
// (/exit, EOF, an error) while a summary is still in flight, and a thread
// writing into the loop's stack frame after that would be a use-after-free.
struct State {
	std::mutex                    mu;
	prepared_compaction::Prepared prepared; // guarded by mu
	std::atomic<bool>             running{false};
};

std::shared_ptr<State> MakeState();

// Start summarising `messages` as it stands now, in the background.
//
// No-op if a pass is already running, or if a finished summary is still
// waiting to be used and remains valid — that one is already paid for.
// A waiting summary that no longer matches `messages` is discarded here,
// which is what stops one stale result from blocking every later pass.
//
// Everything the thread needs is copied, so nothing borrows the caller's
// frame. `composedSystem` must be composed by the caller on its own thread:
// config::ComposeSystem reads the BFS summary snapshot, which a compaction
// can reload underneath a worker.
void Start(const std::shared_ptr<State>& state, const nlohmann::json& messages,
           const config::Auth& auth, const std::string& model, int maxTokens,
           std::string composedSystem);

// If a valid prepared summary is waiting, replace `messages` with the
// compacted history and return true; the summary is consumed either way it
// is found. Returns false when there is nothing usable, leaving `messages`
// untouched so the caller can fall back to the synchronous path.
bool TryApply(State& state, nlohmann::json& messages);

// Drop any waiting summary. Used when the synchronous path is about to
// replace the history, which makes anything held describe a conversation
// that will no longer exist.
void Discard(State& state);

} // namespace compaction_pass

#endif // HAIKU_CLAUDE_CLI_COMPACTION_PASS_H
