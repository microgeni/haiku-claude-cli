#ifndef HAIKU_CLAUDE_CLI_OWNER_RELAY_H
#define HAIKU_CLAUDE_CLI_OWNER_RELAY_H

#include <functional>

// owner_relay — run a piece of work on the thread that owns the
// terminal, from a thread that does not.
//
// Once a turn runs on a worker thread while libedit keeps the prompt
// live, two threads want the tty: the main thread for line editing,
// and the worker when a tool needs a permission prompt. Letting both
// read it is how you get a wedged terminal — the earlier
// repl::BlockStdin() dance exists precisely because of that conflict,
// and it works by forcing readline() to return, which throws away
// whatever the user had half-typed.
//
// This inverts it. The main thread stays the *only* reader. The worker
// posts a closure and blocks; the main thread runs it from
// rl_event_hook, where it already owns the terminal and can save and
// restore the in-progress line around it. Nothing is stolen and
// nothing is discarded.
//
// Deliberately generic — it knows nothing about permissions or tools,
// so the whole hand-off can be unit-tested with plain closures.
namespace owner_relay {

// Install a callback invoked right after a closure is queued, used to
// wake the owner thread if it is blocked in poll(). Without it a
// posted job waits until the owner happens to wake for another reason.
void SetPostNotifier(std::function<void()> notify);

// Mark the calling thread as the owner. Call once from the REPL thread
// before any worker is started.
void SetOwnerThread();

// True when the caller is the owner thread. Lets a caller take the
// direct path instead of posting work to itself.
bool IsOwnerThread();

// Run `fn` on the owner thread and block until it has finished.
//
// Called from the owner thread itself, `fn` runs inline — a turn
// started synchronously must not deadlock against itself.
//
// Returns false without running `fn` if the relay is shut down, so a
// caller can treat it as "no answer available" rather than hanging
// forever while the session tears down.
bool RunOnOwner(const std::function<void()>& fn);

// Owner side: run one pending closure if there is one. Returns true if
// something ran. Cheap to call from a polling hook.
bool ServePending();

// True when a closure is waiting, for a caller that wants to know
// before committing to serve it (e.g. to save the edit line first).
bool HasPending();

// Refuse further work and release every blocked caller. Idempotent.
// Call when the session is ending, or a worker will block forever on a
// main thread that has stopped serving.
void Shutdown();

// Re-open the relay after a Shutdown(). Exists for tests; a session
// shuts the relay down exactly once, on the way out.
void Reset();

} // namespace owner_relay

#endif // HAIKU_CLAUDE_CLI_OWNER_RELAY_H
