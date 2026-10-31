// TurnLock unit test.
//
// The turn token is what makes a session's conversation history safe to
// write when both the local REPL thread and the Telegram worker thread
// can append to it. The bug it exists to prevent is not a crash — it is
// a silent deletion:
//
//   local thread                     Telegram worker
//   ------------                     ---------------
//   snapshot = messages              .
//   .                                messages += remote exchange
//   turn fails                       .
//   messages = snapshot   <-- the remote exchange is gone
//
// The history had the exchange, history.json had it, and then a failed
// local turn erased it. Nothing reports an error, which is why this is
// tested rather than eyeballed.
//
// Test 1 reproduces that interleaving deterministically with no lock, so
// the test is known to be capable of failing. Tests 2-3 assert the real
// TurnLock prevents it under genuine thread contention. Tests 4-6 cover
// the shutdown semantics, where a waiter must be woken rather than left
// holding out for a turn nobody will release.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "../../src/turn_lock.h"

namespace {

// A stand-in for the session's messages[] array. Strings, not JSON, so
// this test links nothing but turn_lock.cpp.
using History = std::vector<std::string>;

// One local turn: snapshot, append, and roll back if it failed. This is
// the shape of session.cpp's run_turn + RunTurn. `windowMs` stands in for
// the duration of SendWithTools — the window a remote exchange used to
// slip into. It is a real sleep because the defect is a lost update, and
// a window measured in yields is too narrow to catch it reliably.
void LocalTurn(turn_lock::TurnLock* lock, History& history, bool succeeds,
               int windowMs = 0)
{
	turn_lock::TurnLock::Scope scope(lock);
	const History snapshot = history;
	history.push_back("local-user");
	if (windowMs > 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(windowMs));
	else
		std::this_thread::yield();
	history.push_back("local-assistant");
	if (!succeeds)
		history = snapshot; // rollback
}

// One remote exchange appended by the Telegram worker, as the
// SetSharedHistoryAppender lambda does.
void RemoteAppend(turn_lock::TurnLock* lock, History& history, int n)
{
	turn_lock::TurnLock::Scope scope(lock);
	history.push_back("remote-user-" + std::to_string(n));
	std::this_thread::yield();
	history.push_back("remote-assistant-" + std::to_string(n));
}

int CountPrefixed(const History& history, const std::string& prefix)
{
	int n = 0;
	for (const auto& e : history) {
		if (e.compare(0, prefix.size(), prefix) == 0) ++n;
	}
	return n;
}

} // namespace

// 1. The defect, reproduced with no lock and a fixed interleaving. If
//    this ever stops failing-without-the-lock, the test below proves
//    nothing.
TEST_CASE("an unlocked rollback discards a concurrent remote exchange")
{
	History history{"old-user", "old-assistant"};

	// Local turn starts: snapshot taken outside any critical section.
	const History snapshot = history;
	history.push_back("local-user");

	// Remote exchange lands while the local turn is in flight.
	history.push_back("remote-user-1");
	history.push_back("remote-assistant-1");

	// Local turn fails and restores the snapshot.
	history = snapshot;

	CHECK(CountPrefixed(history, "remote-") == 0); // silently erased
	CHECK(history.size() == 2);
}

// 2. Under the lock the same two operations cannot interleave, so a
//    failed local turn can no longer erase a remote exchange.
TEST_CASE("the turn lock keeps a failed local turn from erasing remote work")
{
	turn_lock::TurnLock lock;
	History history;

	// Few local turns, each with a wide window, against a worker
	// appending throughout: without the lock the rollback lands on top
	// of a remote append with near-certainty rather than by luck.
	constexpr int kRemote = 60;
	constexpr int kLocal  = 20;

	std::atomic<bool> workerDone{false};
	std::thread worker([&] {
		for (int i = 0; i < kRemote; ++i) {
			RemoteAppend(&lock, history, i);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		workerDone = true;
	});

	for (int i = 0; i < kLocal; ++i)
		LocalTurn(&lock, history, /*succeeds=*/false, /*windowMs=*/2);

	worker.join();
	CHECK(workerDone.load());

	// Every remote exchange survives, in full, despite 20 rollbacks.
	CHECK(CountPrefixed(history, "remote-user-") == kRemote);
	CHECK(CountPrefixed(history, "remote-assistant-") == kRemote);
	// Failed local turns left nothing behind.
	CHECK(CountPrefixed(history, "local-") == 0);
	CHECK(static_cast<int>(history.size()) == kRemote * 2);
}

// 3. Mutual exclusion also means a remote exchange is never split by a
//    local turn's appends: its two messages stay adjacent. A torn pair
//    would be sent to the API as an orphaned user message.
TEST_CASE("remote exchanges stay contiguous under contention")
{
	turn_lock::TurnLock lock;
	History history;

	constexpr int kRemote = 150;

	std::thread worker([&] {
		for (int i = 0; i < kRemote; ++i)
			RemoteAppend(&lock, history, i);
	});

	for (int i = 0; i < kRemote; ++i)
		LocalTurn(&lock, history, /*succeeds=*/true); // these turns keep their messages

	worker.join();

	for (size_t i = 0; i < history.size(); ++i) {
		if (history[i].compare(0, 12, "remote-user-") == 0) {
			REQUIRE(i + 1 < history.size());
			const std::string n = history[i].substr(12);
			CHECK(history[i + 1] == "remote-assistant-" + n);
		}
	}
	CHECK(CountPrefixed(history, "local-user") == kRemote);
}

// 4. Only one holder at a time — the property everything above rests on.
TEST_CASE("the lock admits one holder at a time")
{
	turn_lock::TurnLock lock;
	std::atomic<int> concurrent{0};
	std::atomic<int> maxConcurrent{0};

	auto hammer = [&] {
		for (int i = 0; i < 40; ++i) {
			turn_lock::TurnLock::Scope scope(&lock);
			const int now = ++concurrent;
			int prev = maxConcurrent.load();
			while (now > prev && !maxConcurrent.compare_exchange_weak(prev, now))
				;
			// Stay inside the section long enough that an overlap would
			// actually be observed. Without this the section is so short
			// that two unsynchronised threads can miss each other and the
			// test passes with no lock at all.
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			--concurrent;
		}
	};

	std::thread a(hammer);
	std::thread b(hammer);
	a.join();
	b.join();

	CHECK(maxConcurrent.load() == 1);
	CHECK(lock.Held() == false);
}

// 5. Cancel() releases a waiter so shutdown cannot deadlock, and grants
//    it nothing: taking the token on a cancelled lock would leave it set
//    with no matching Release() on the tear-down path.
TEST_CASE("cancel wakes a blocked waiter and grants no token")
{
	turn_lock::TurnLock lock;
	lock.Acquire(); // held by the "local turn"
	CHECK(lock.Held());

	std::atomic<bool> returned{false};
	std::thread waiter([&] {
		lock.Acquire();     // blocks: the token is held
		returned = true;
	});

	// Give the waiter time to actually block rather than race past.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	CHECK(returned.load() == false);

	lock.Cancel();
	waiter.join();
	CHECK(returned.load() == true);
	CHECK(lock.Cancelled());
}

// 6. Reset() re-arms a cancelled lock, which is what /remote-control off
//    then on does. Without it a restarted bridge would get a lock that
//    excludes nothing.
TEST_CASE("reset re-arms a cancelled lock")
{
	turn_lock::TurnLock lock;
	lock.Cancel();
	CHECK(lock.Cancelled());

	lock.Reset();
	CHECK(lock.Cancelled() == false);
	CHECK(lock.Held() == false);

	lock.Acquire();
	CHECK(lock.Held());
	lock.Release();
	CHECK(lock.Held() == false);
}
