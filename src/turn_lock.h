#ifndef TURN_LOCK_H
#define TURN_LOCK_H

#include <condition_variable>
#include <mutex>

namespace turn_lock {

// TurnLock serialises the one thing a session has exactly one of: the
// right to mutate the conversation history.
//
// A session has two writers to its `messages[]` array — the local
// REPL/GUI thread running a typed turn, and the Telegram worker thread
// appending a completed remote exchange. They must never run
// concurrently, and not merely because concurrent access to a
// std::vector is undefined: a local turn takes a pre-turn snapshot and
// restores it if the turn fails, so a remote exchange that lands inside
// that window is silently erased by the rollback. The same applies to a
// compaction splice, which replaces the array wholesale.
//
// The critical section a caller must hold is therefore the whole span
// from capturing the snapshot to the last write of the history — not
// just the API call. See the comment in session.cpp's run_turn.
//
// Cancel() exists because the lock outlives neither the session nor its
// waiters: on shutdown a thread blocked in Acquire() must wake and
// unblock rather than wait for a turn that will never be released.
// Reset() re-arms the lock when the bridge is restarted.
class TurnLock {
public:
	TurnLock() = default;

	TurnLock(const TurnLock&)            = delete;
	TurnLock& operator=(const TurnLock&) = delete;

	// Blocks until no other turn holds the lock, then takes it. Returns
	// immediately — without taking anything — once Cancel() has been
	// called, so a shutting-down session cannot deadlock a waiter.
	void Acquire();

	// Releases the lock and wakes one waiter. Safe to call when the lock
	// is not held (a cancelled Acquire() takes nothing).
	void Release();

	// Permanently wakes every waiter until Reset(). Called from Stop().
	void Cancel();

	// Clears the cancelled flag and any stale held state. Called from
	// Start() so a restarted bridge gets a usable lock.
	void Reset();

	// True while a turn holds the lock. For tests and diagnostics only:
	// acting on this is a race by construction.
	bool Held() const;

	// True once Cancel() has been called and before Reset().
	bool Cancelled() const;

	// RAII holder. Constructing with a null pointer is a deliberate
	// no-op, so a call site that only sometimes needs the lock can say
	// so with a pointer instead of duplicating the scope.
	class Scope {
	public:
		explicit Scope(TurnLock* lock) : fLock(lock)
		{
			if (fLock != nullptr) fLock->Acquire();
		}

		~Scope()
		{
			if (fLock != nullptr) fLock->Release();
		}

		Scope(const Scope&)            = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		TurnLock* fLock;
	};

private:
	mutable std::mutex      fMu;
	std::condition_variable fCv;
	bool                    fInProgress = false;
	bool                    fCancelled  = false;
};

} // namespace turn_lock

#endif // TURN_LOCK_H
