#include "owner_relay.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace owner_relay {

namespace {

// One posted closure and the state the poster waits on.
struct Job {
	const std::function<void()>* fn   = nullptr;
	bool                         done = false;
};

std::mutex              g_mutex;
std::condition_variable g_posted;   // owner waits / is notified of new work
std::condition_variable g_finished; // posters wait for their own job
std::deque<Job*>        g_queue;
std::thread::id         g_owner;
bool                    g_haveOwner = false;
bool                    g_shutdown  = false;
std::function<void()>   g_notify;

} // namespace

void SetPostNotifier(std::function<void()> notify)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_notify = std::move(notify);
}

void SetOwnerThread()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_owner     = std::this_thread::get_id();
	g_haveOwner = true;
}

bool IsOwnerThread()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_haveOwner && std::this_thread::get_id() == g_owner;
}

bool RunOnOwner(const std::function<void()>& fn)
{
	if (!fn) return false;

	{
		std::unique_lock<std::mutex> lock(g_mutex);
		if (g_shutdown) return false;

		// On the owner thread there is nobody to hand off to, and
		// waiting would deadlock against ourselves. The same is true
		// when no owner was ever registered (one-shot mode never
		// starts a session): queueing would wait on g_finished for a
		// thread that does not exist, which hung every headless tool
		// call at AskPermission (2026-11-10).
		if (!g_haveOwner || std::this_thread::get_id() == g_owner) {
			lock.unlock();
			fn();
			return true;
		}

		Job job;
		job.fn = &fn;
		g_queue.push_back(&job);
		g_posted.notify_one();
		// Kick the owner out of poll() so it services this promptly.
		if (g_notify) g_notify();

		// Wait for this specific job: several workers may be queued,
		// and each must only return once its own closure has run.
		g_finished.wait(lock, [&job]() { return job.done || g_shutdown; });
		if (!job.done) {
			// Shut down before our turn came up — drop the job so the
			// owner cannot dereference a dead stack frame.
			for (auto it = g_queue.begin(); it != g_queue.end(); ++it) {
				if (*it == &job) { g_queue.erase(it); break; }
			}
			return false;
		}
	}
	return true;
}

bool ServePending()
{
	Job* job = nullptr;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_queue.empty()) return false;
		job = g_queue.front();
		g_queue.pop_front();
	}

	// Run the closure with the lock released: it draws a menu and reads
	// the terminal, which takes as long as the user takes, and must not
	// block other threads from posting meanwhile.
	if (job->fn != nullptr) (*job->fn)();

	{
		std::lock_guard<std::mutex> lock(g_mutex);
		job->done = true;
	}
	// Every waiter shares one condition variable, so wake them all and
	// let each re-check its own job.
	g_finished.notify_all();
	return true;
}

bool HasPending()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return !g_queue.empty();
}

void Shutdown()
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_shutdown = true;
		g_queue.clear();
	}
	g_posted.notify_all();
	g_finished.notify_all();
}

void Reset()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_shutdown = false;
	g_queue.clear();
	g_notify = nullptr;
}

} // namespace owner_relay
