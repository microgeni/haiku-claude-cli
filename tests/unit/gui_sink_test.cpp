// Unit tests for GuiSink's prompt/reply semaphore discipline
// (docs/TABS_PLAN.md §13.4a).
//
// These cover the two latent bugs the deferral work uncovered, both of
// which are silent — they present as a hang, with nothing logged:
//
//   * Stop while a prompt is unanswered. The worker is parked in sem_wait,
//     not inside the API call, so it never observes the cancel flag.
//     ChatSession::Cancel() used to set the flag and nothing else, which
//     left the worker parked forever and made Stop read as dead.
//   * Tab close / window quit while a prompt is unanswered. Join() joined
//     a thread that could never exit.
//
// Both are fixed by ReleasePending(), tested here. The third test is the
// subtle one: a reply racing a release must not post the semaphore twice,
// or the *next* prompt is answered before it is ever asked.
//
// GuiSink is linked directly; the handful of api::/tools:: symbols it
// references are stubbed below so the test stays free of the API client,
// the tool registry and the rest of the GUI.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <unordered_set>

#include "gui_sink.h"

// ── Stubs for the symbols gui_sink.cpp references ──────────────────────────

namespace api {
std::atomic<bool> g_ludicrous_mode { false };
std::unordered_set<std::string>& AlwaysAllowed()
{
	static std::unordered_set<std::string> allowed;
	return allowed;
}
} // namespace api

namespace tools {
bool RequiresPermission(const std::string&, const nlohmann::json&)
{
	return true;
}
std::string GuiDiff(const std::string&, const nlohmann::json&)
{
	return std::string();
}
} // namespace tools


// A default-constructed BMessenger is invalid, so SendMessage() fails
// harmlessly — exactly what we want: the prompt never reaches a window, so
// the worker stays parked until the test releases it.
static gui::GuiSink MakeSink()
{
	return gui::GuiSink(BMessenger());
}

namespace {

// Park a thread in AskPermission and wait until it is actually blocked.
struct ParkedWorker {
	gui::GuiSink&           sink;
	std::atomic<bool>       finished { false };
	std::atomic<int>        result   { -99 };
	std::thread             thread;

	explicit ParkedWorker(gui::GuiSink& s) : sink(s)
	{
		thread = std::thread([this] {
			const sink::Permission p =
				this->sink.AskPermission("Bash", "rm -rf /");
			this->result.store(static_cast<int>(p));
			this->finished.store(true);
		});
		// Wait for the worker to reach sem_wait rather than sleeping a
		// fixed amount: IsPromptPending() is set before the post.
		for (int i = 0; i < 200 && !sink.IsPromptPending(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}

	~ParkedWorker() { if (thread.joinable()) thread.join(); }

	bool WaitForFinish(int ms = 500) const
	{
		for (int i = 0; i < ms; ++i) {
			if (finished.load()) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return false;
	}
};

} // namespace


TEST_CASE("a parked permission prompt is released by ReleasePending as a deny")
{
	// This is Stop-while-waiting and close-while-waiting. Before the fix
	// there was no way to get the worker out of here at all.
	gui::GuiSink sink = MakeSink();
	ParkedWorker worker(sink);

	REQUIRE(sink.IsPromptPending());
	CHECK_FALSE(worker.finished.load());

	sink.ReleasePending();

	REQUIRE(worker.WaitForFinish());
	CHECK(worker.result.load() == static_cast<int>(sink::Permission::kDeny));
	CHECK_FALSE(sink.IsPromptPending());
}


TEST_CASE("a normal reply still allows, and clears the pending flag")
{
	gui::GuiSink sink = MakeSink();
	ParkedWorker worker(sink);

	sink.DeliverPermissionReply(true);

	REQUIRE(worker.WaitForFinish());
	CHECK(worker.result.load() == static_cast<int>(sink::Permission::kAllow));
	CHECK_FALSE(sink.IsPromptPending());
}


TEST_CASE("a reply racing a release does not leak a semaphore token")
{
	// The regression this guards: if both DeliverPermissionReply() and
	// ReleasePending() posted unconditionally, the semaphore would sit at
	// 1 with nothing waiting, and the NEXT prompt would fall straight
	// through sem_wait — auto-answering a question the user never saw.
	gui::GuiSink sink = MakeSink();

	{
		ParkedWorker first(sink);
		sink.DeliverPermissionReply(true);   // the answer
		sink.ReleasePending();               // ...and a close arriving late
		REQUIRE(first.WaitForFinish());
		CHECK(first.result.load() == static_cast<int>(sink::Permission::kAllow));
	}

	// Second prompt: it must block, not inherit a stale token.
	ParkedWorker second(sink);
	CHECK_FALSE(second.WaitForFinish(150));   // still parked — correct
	CHECK(sink.IsPromptPending());

	sink.ReleasePending();
	REQUIRE(second.WaitForFinish());
	CHECK(second.result.load() == static_cast<int>(sink::Permission::kDeny));
}


TEST_CASE("a parked choice prompt is released as cancelled")
{
	// AskChoice shares fPermSem with AskPermission, so it has the same
	// defect and needs the same release path — covering only one of the
	// two would move the bug rather than fix it.
	gui::GuiSink sink = MakeSink();

	std::atomic<int>  chosen { -99 };
	std::atomic<bool> done   { false };
	std::thread worker([&] {
		chosen.store(sink.AskChoice("Pick one", { "a", "b", "c" }));
		done.store(true);
	});
	for (int i = 0; i < 200 && !sink.IsPromptPending(); ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));

	REQUIRE(sink.IsPromptPending());
	CHECK_FALSE(done.load());

	sink.ReleasePending();

	for (int i = 0; i < 500 && !done.load(); ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	worker.join();

	CHECK(done.load());
	CHECK(chosen.load() == -1);          // -1 = cancelled
	CHECK_FALSE(sink.IsPromptPending());
}
