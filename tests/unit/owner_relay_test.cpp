#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "../../src/owner_relay.h"

using namespace std::chrono_literals;

TEST_CASE("work posted from a worker runs on the owner thread")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();
	const auto ownerId = std::this_thread::get_id();

	std::atomic<bool>    ran{false};
	std::thread::id      ranOn;
	std::atomic<bool>    returned{false};

	std::thread worker([&]() {
		owner_relay::RunOnOwner([&]() {
			ranOn = std::this_thread::get_id();
			ran.store(true);
		});
		returned.store(true);
	});

	// The owner must serve it; until then the worker stays blocked.
	for (int i = 0; i < 200 && !ran.load(); ++i) {
		owner_relay::ServePending();
		std::this_thread::sleep_for(1ms);
	}
	worker.join();

	CHECK(ran.load());
	CHECK(returned.load());
	// The whole point: the closure ran on the terminal-owning thread.
	CHECK(ranOn == ownerId);
}

TEST_CASE("RunOnOwner blocks until the work is actually served")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();

	std::atomic<bool> returned{false};
	std::thread worker([&]() {
		owner_relay::RunOnOwner([]() { std::this_thread::sleep_for(5ms); });
		returned.store(true);
	});

	// Nothing served yet, so the worker cannot have come back.
	std::this_thread::sleep_for(20ms);
	CHECK_FALSE(returned.load());

	while (!owner_relay::ServePending()) std::this_thread::sleep_for(1ms);
	worker.join();
	CHECK(returned.load());
}

TEST_CASE("posting from the owner thread runs inline instead of deadlocking")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();
	// A turn started synchronously on the owner thread must not wait for
	// itself to serve the queue.
	bool ran = false;
	CHECK(owner_relay::RunOnOwner([&]() { ran = true; }));
	CHECK(ran);
	CHECK_FALSE(owner_relay::HasPending());
}

TEST_CASE("several workers are each released only by their own job")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();

	constexpr int kWorkers = 6;
	std::atomic<int>         ranCount{0};
	std::atomic<int>         returnedCount{0};
	std::vector<std::thread> workers;
	for (int i = 0; i < kWorkers; ++i) {
		workers.emplace_back([&]() {
			owner_relay::RunOnOwner([&]() { ranCount.fetch_add(1); });
			returnedCount.fetch_add(1);
		});
	}

	for (int i = 0; i < 2000 && ranCount.load() < kWorkers; ++i) {
		owner_relay::ServePending();
		std::this_thread::sleep_for(1ms);
	}
	for (auto& w : workers) w.join();

	CHECK(ranCount.load()      == kWorkers);
	CHECK(returnedCount.load() == kWorkers);
	CHECK_FALSE(owner_relay::HasPending());
}

TEST_CASE("shutdown releases a blocked worker instead of hanging it")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();

	std::atomic<bool> returned{false};
	std::atomic<bool> result{true};
	std::thread worker([&]() {
		// Never served: the session is tearing down.
		result.store(owner_relay::RunOnOwner([]() {}));
		returned.store(true);
	});

	std::this_thread::sleep_for(10ms);
	CHECK_FALSE(returned.load());

	owner_relay::Shutdown();
	worker.join();

	CHECK(returned.load());
	// Reported as "no answer", so the caller can deny rather than hang.
	CHECK_FALSE(result.load());
}

TEST_CASE("after shutdown new work is refused immediately")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();
	owner_relay::Shutdown();

	bool ran = false;
	std::thread worker([&]() {
		CHECK_FALSE(owner_relay::RunOnOwner([&]() { ran = true; }));
	});
	worker.join();
	CHECK_FALSE(ran);
	owner_relay::Reset();
}

TEST_CASE("serving an empty queue is a cheap no-op")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();
	CHECK_FALSE(owner_relay::ServePending());
	CHECK_FALSE(owner_relay::HasPending());
}

TEST_CASE("an empty closure is rejected rather than queued")
{
	owner_relay::Reset();
	owner_relay::SetOwnerThread();
	CHECK_FALSE(owner_relay::RunOnOwner(nullptr));
	CHECK_FALSE(owner_relay::HasPending());
}
