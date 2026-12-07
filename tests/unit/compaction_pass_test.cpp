// Unit tests for the prepared-compaction state machine.
//
// prepared_compaction_test covers the pure policy. This covers the part
// that actually runs: the background pass's gating (one at a time, no
// duplicate work, stale results dropped), what it does with a failure, and
// that a turn arriving while the pass ran survives the splice.
//
// api::SendConversation is stubbed, so the whole pass runs without a
// network — but the real thread, the real mutex and the real state
// transitions are exercised, which is where the bugs would be.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/compaction_pass.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include "../../src/api.h"

using json = nlohmann::json;

// ── Stub control ────────────────────────────────────────────────────────

namespace {

struct StubControl {
	std::atomic<int>  calls{0};
	std::atomic<int>  exitCode{0};
	std::string       summary{"BACKGROUND SUMMARY"};
	// When set, the stub blocks until released, so a test can observe the
	// pass while it is still in flight.
	std::atomic<bool> hold{false};
	std::mutex              mu;
	std::condition_variable cv;
	std::atomic<bool>       released{false};

	void Release()
	{
		released.store(true);
		cv.notify_all();
	}

	void Reset()
	{
		calls.store(0);
		exitCode.store(0);
		summary = "BACKGROUND SUMMARY";
		hold.store(false);
		released.store(false);
	}
};

StubControl g_stub;

// Spin until `pred` holds or the deadline passes. Returns pred's final
// value, so a test fails on timeout rather than hanging.
template <typename Pred>
bool WaitFor(Pred pred, int timeoutMs = 4000)
{
	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::milliseconds(timeoutMs);
	while (std::chrono::steady_clock::now() < deadline) {
		if (pred()) return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return pred();
}

json UserMsg(const std::string& t) { return json{{"role","user"},{"content",t}}; }
json AsstMsg(const std::string& t) { return json{{"role","assistant"},{"content",t}}; }

json History(int turns)
{
	json h = json::array();
	for (int i = 0; i < turns; ++i) {
		h.push_back(UserMsg("q" + std::to_string(i)));
		h.push_back(AsstMsg("a" + std::to_string(i)));
	}
	return h;
}

// Run a pass and wait for it to settle.
void StartAndSettle(const std::shared_ptr<compaction_pass::State>& st,
                    const json& messages)
{
	compaction_pass::Start(st, messages, config::Auth{}, "test-model", 1024,
		"system");
	REQUIRE(WaitFor([&]{ return !st->running.load(); }));
}

} // namespace

// ── Stubs for the symbols compaction_pass.cpp references ────────────────

namespace api {

SendResult SendConversation(config::Auth, const std::string&, int,
                           const json&, const std::string&, bool,
                           OutputSink*)
{
	g_stub.calls.fetch_add(1);
	if (g_stub.hold.load()) {
		std::unique_lock<std::mutex> lk(g_stub.mu);
		g_stub.cv.wait_for(lk, std::chrono::seconds(5),
			[]{ return g_stub.released.load(); });
	}
	SendResult r;
	r.exit_code      = g_stub.exitCode.load();
	r.assistant_text = r.exit_code == 0 ? g_stub.summary : std::string{};
	r.input_tokens   = 1234;
	r.output_tokens  = 56;
	return r;
}

} // namespace api

namespace config {
void LogLine(const std::string&) {}
} // namespace config

// ── Tests ───────────────────────────────────────────────────────────────

TEST_CASE("a background pass produces a summary that can be spliced")
{
	g_stub.Reset();
	auto st = compaction_pass::MakeState();
	json h  = History(4);

	StartAndSettle(st, h);
	CHECK(g_stub.calls.load() == 1);

	// The conversation continued while the pass ran.
	h.push_back(UserMsg("q4"));
	h.push_back(AsstMsg("a4"));

	json messages = h;
	REQUIRE(compaction_pass::TryApply(*st, messages));

	// marker + summary + the turn that arrived during the pass.
	REQUIRE(messages.size() == 4);
	CHECK(messages[1]["content"] == "BACKGROUND SUMMARY");
	CHECK(messages[2]["content"] == "q4");
	CHECK(messages[3]["content"] == "a4");
}

TEST_CASE("the summary is consumed, so it cannot be spliced twice")
{
	g_stub.Reset();
	auto st = compaction_pass::MakeState();
	const json h = History(3);

	StartAndSettle(st, h);

	json first = h;
	REQUIRE(compaction_pass::TryApply(*st, first));

	json second = h;
	CHECK_FALSE(compaction_pass::TryApply(*st, second));
	CHECK(second == h); // untouched on failure
}

TEST_CASE("only one pass runs at a time")
{
	g_stub.Reset();
	g_stub.hold.store(true);
	auto st = compaction_pass::MakeState();
	const json h = History(4);

	compaction_pass::Start(st, h, config::Auth{}, "m", 1024, "sys");
	REQUIRE(WaitFor([&]{ return g_stub.calls.load() == 1; }));
	CHECK(st->running.load());

	// Further attempts while one is in flight must not spawn more work.
	compaction_pass::Start(st, h, config::Auth{}, "m", 1024, "sys");
	compaction_pass::Start(st, h, config::Auth{}, "m", 1024, "sys");
	CHECK(g_stub.calls.load() == 1);

	g_stub.Release();
	REQUIRE(WaitFor([&]{ return !st->running.load(); }));
}

TEST_CASE("a valid waiting summary is not re-computed")
{
	g_stub.Reset();
	auto st = compaction_pass::MakeState();
	const json h = History(4);

	StartAndSettle(st, h);
	CHECK(g_stub.calls.load() == 1);

	// Still valid against the same history: paying for another summary
	// would be spending tokens to replace one already bought.
	compaction_pass::Start(st, h, config::Auth{}, "m", 1024, "sys");
	CHECK(g_stub.calls.load() == 1);
}

TEST_CASE("a stale waiting summary is dropped and does not block later passes")
{
	// The regression this guards: a summary left ready but unusable would
	// make every later Start return early, disabling prepared compaction for
	// the rest of the session.
	g_stub.Reset();
	auto st = compaction_pass::MakeState();
	const json h = History(4);

	StartAndSettle(st, h);
	REQUIRE(g_stub.calls.load() == 1);

	// A manual /compact replaced the history; the held summary describes a
	// conversation that no longer exists.
	const json compacted = json::array({
		UserMsg("[previous conversation context follows]"),
		AsstMsg("some earlier summary"),
		UserMsg("q-new"),
		AsstMsg("a-new"),
	});

	g_stub.summary = "SECOND SUMMARY";
	StartAndSettle(st, compacted);
	CHECK(g_stub.calls.load() == 2); // it ran again

	json messages = compacted;
	REQUIRE(compaction_pass::TryApply(*st, messages));
	CHECK(messages[1]["content"] == "SECOND SUMMARY");
}

TEST_CASE("a failed pass leaves nothing to splice and frees the slot")
{
	g_stub.Reset();
	g_stub.exitCode.store(1);
	auto st = compaction_pass::MakeState();
	const json h = History(3);

	StartAndSettle(st, h);
	CHECK(g_stub.calls.load() == 1);

	json messages = h;
	CHECK_FALSE(compaction_pass::TryApply(*st, messages));
	CHECK(messages == h);

	// The slot must be free, or one transport error would disable prepared
	// compaction permanently.
	CHECK_FALSE(st->running.load());
	g_stub.exitCode.store(0);
	g_stub.summary = "AFTER RECOVERY";
	StartAndSettle(st, h);
	CHECK(g_stub.calls.load() == 2);

	json after = h;
	REQUIRE(compaction_pass::TryApply(*st, after));
	CHECK(after[1]["content"] == "AFTER RECOVERY");
}

TEST_CASE("Discard throws away a waiting summary")
{
	g_stub.Reset();
	auto st = compaction_pass::MakeState();
	const json h = History(3);

	StartAndSettle(st, h);
	compaction_pass::Discard(*st);

	json messages = h;
	CHECK_FALSE(compaction_pass::TryApply(*st, messages));
}

TEST_CASE("an empty or non-array history starts no pass")
{
	g_stub.Reset();
	auto st = compaction_pass::MakeState();

	compaction_pass::Start(st, json::array(), config::Auth{}, "m", 1024, "s");
	compaction_pass::Start(st, json::object(), config::Auth{}, "m", 1024, "s");
	compaction_pass::Start(nullptr, History(2), config::Auth{}, "m", 1024, "s");

	CHECK(g_stub.calls.load() == 0);
}

TEST_CASE("a pass abandoned by its owner does not crash")
{
	// The session can end while a pass is in flight. State is shared, so the
	// thread must be able to finish and write its result after the owner has
	// dropped its reference.
	g_stub.Reset();
	g_stub.hold.store(true);

	std::weak_ptr<compaction_pass::State> weak;
	{
		auto st = compaction_pass::MakeState();
		weak = st;
		compaction_pass::Start(st, History(3), config::Auth{}, "m", 1024, "s");
		REQUIRE(WaitFor([&]{ return g_stub.calls.load() == 1; }));
	} // owner goes away mid-pass

	// The thread still holds a reference, so the state is alive.
	CHECK_FALSE(weak.expired());
	g_stub.Release();
	// Once the pass finishes and releases its reference, the state goes.
	CHECK(WaitFor([&]{ return weak.expired(); }));
}
