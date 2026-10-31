#include "turn_lock.h"

namespace turn_lock {

void TurnLock::Acquire()
{
	std::unique_lock<std::mutex> lk(fMu);
	fCv.wait(lk, [this] { return !fInProgress || fCancelled; });
	// A cancelled lock grants nothing: the waiter is being released so it
	// can unwind, not so it can start a turn. Taking the flag here would
	// leave it set with no matching Release() on the shutdown path.
	if (fCancelled) return;
	fInProgress = true;
}

void TurnLock::Release()
{
	{
		std::lock_guard<std::mutex> lk(fMu);
		fInProgress = false;
	}
	// notify_all rather than notify_one: Cancel() may have left several
	// waiters, and waking only one would strand the rest.
	fCv.notify_all();
}

void TurnLock::Cancel()
{
	{
		std::lock_guard<std::mutex> lk(fMu);
		fCancelled = true;
	}
	fCv.notify_all();
}

void TurnLock::Reset()
{
	std::lock_guard<std::mutex> lk(fMu);
	fCancelled  = false;
	fInProgress = false;
}

bool TurnLock::Held() const
{
	std::lock_guard<std::mutex> lk(fMu);
	return fInProgress;
}

bool TurnLock::Cancelled() const
{
	std::lock_guard<std::mutex> lk(fMu);
	return fCancelled;
}

} // namespace turn_lock
