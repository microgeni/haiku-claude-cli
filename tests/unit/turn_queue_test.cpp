#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>

#include "../../src/turn_queue.h"

using turn_queue::Action;

namespace {

// Feed a whole string, returning the action of the last byte.
Action FeedAll(const std::string& s)
{
	Action a = Action::kIgnored;
	for (const char c : s) a = turn_queue::Feed(c);
	return a;
}

} // namespace

TEST_CASE("nothing is collected unless a turn is open")
{
	turn_queue::End();
	CHECK(turn_queue::Feed('a') == Action::kIgnored);
	CHECK(turn_queue::Draft().empty());
}

TEST_CASE("typing during a turn builds a draft, Tab completes it")
{
	turn_queue::Begin();
	CHECK(FeedAll("fix the test") == Action::kBuffered);
	CHECK(turn_queue::Draft() == "fix the test");
	CHECK_FALSE(turn_queue::HasQueued());

	CHECK(turn_queue::Feed('\t') == Action::kQueued);
	CHECK(turn_queue::HasQueued());
	// Completing clears the draft; the text moved to the queue.
	CHECK(turn_queue::Draft().empty());

	std::string out;
	CHECK(turn_queue::TakeQueued(out));
	CHECK(out == "fix the test");
	// Collecting consumes it.
	CHECK_FALSE(turn_queue::HasQueued());
	CHECK_FALSE(turn_queue::TakeQueued(out));
	turn_queue::End();
}

TEST_CASE("Tab on an empty draft queues nothing")
{
	turn_queue::Begin();
	CHECK(turn_queue::Feed('\t') == Action::kIgnored);
	CHECK_FALSE(turn_queue::HasQueued());
	turn_queue::End();
}

TEST_CASE("backspace erases, and erases a UTF-8 character whole")
{
	turn_queue::Begin();
	FeedAll("ab");
	CHECK(turn_queue::Feed(0x7f) == Action::kBuffered);
	CHECK(turn_queue::Draft() == "a");
	// Backspace past the start is not an edit.
	turn_queue::Feed(0x7f);
	CHECK(turn_queue::Draft().empty());
	CHECK(turn_queue::Feed(0x7f) == Action::kIgnored);

	// A 3-byte character must not be left half-erased and malformed.
	FeedAll("x\xE2\x9C\x93");          // "x" + U+2713
	CHECK(turn_queue::Draft() == "x\xE2\x9C\x93");
	turn_queue::Feed(0x08);
	CHECK(turn_queue::Draft() == "x");
	turn_queue::End();
}

TEST_CASE("control bytes the guard owns are ignored")
{
	turn_queue::Begin();
	// Esc and Ctrl+X are handled by EscInterruptGuard; CR/LF are not
	// a queue gesture. None may pollute the draft.
	for (const char c : { '\x1b', '\x18', '\r', '\n', '\x03' })
		CHECK(turn_queue::Feed(c) == Action::kIgnored);
	CHECK(turn_queue::Draft().empty());
	turn_queue::End();
}

TEST_CASE("an unfinished draft is dropped when the turn ends")
{
	turn_queue::Begin();
	FeedAll("half typed");
	turn_queue::End();
	// Never completed with Tab, so it was never asked to be sent.
	CHECK(turn_queue::Draft().empty());
	std::string out;
	CHECK_FALSE(turn_queue::TakeQueued(out));
}

TEST_CASE("a completed draft survives into the next turn")
{
	turn_queue::Begin();
	FeedAll("next thing");
	turn_queue::Feed('\t');
	turn_queue::End();
	// Collected by the REPL loop after the turn returns.
	std::string out;
	REQUIRE(turn_queue::TakeQueued(out));
	CHECK(out == "next thing");
}

TEST_CASE("the draft is bounded, so a stuck key cannot grow it forever")
{
	turn_queue::Begin();
	for (int i = 0; i < 9000; ++i) turn_queue::Feed('x');
	CHECK(turn_queue::Draft().size() <= 4096u);
	turn_queue::End();
}

TEST_CASE("several drafts queue up and come back in order")
{
	turn_queue::Begin();
	FeedAll("first");  turn_queue::Feed('\t');
	FeedAll("second"); turn_queue::Feed('\t');
	FeedAll("third");  turn_queue::Feed('\t');
	CHECK(turn_queue::QueuedCount() == 3u);

	// Order matters: these are follow-ups to each other.
	std::string out;
	REQUIRE(turn_queue::TakeQueued(out)); CHECK(out == "first");
	REQUIRE(turn_queue::TakeQueued(out)); CHECK(out == "second");
	REQUIRE(turn_queue::TakeQueued(out)); CHECK(out == "third");
	CHECK_FALSE(turn_queue::TakeQueued(out));
	CHECK(turn_queue::QueuedCount() == 0u);
	turn_queue::End();
}

TEST_CASE("Enqueue adds a whole line without going through Feed")
{
	turn_queue::Begin();
	turn_queue::Enqueue("a whole line");
	turn_queue::Enqueue("");            // empty is not a message
	CHECK(turn_queue::QueuedCount() == 1u);
	std::string out;
	REQUIRE(turn_queue::TakeQueued(out));
	CHECK(out == "a whole line");
	turn_queue::End();
}

TEST_CASE("ending a turn drops the draft but keeps the queue")
{
	turn_queue::Begin();
	FeedAll("queued"); turn_queue::Feed('\t');
	FeedAll("half typed");
	turn_queue::End();
	// The completed one survives for the REPL to collect; the
	// uncompleted one does not.
	CHECK(turn_queue::Draft().empty());
	CHECK(turn_queue::QueuedCount() == 1u);
	std::string out;
	REQUIRE(turn_queue::TakeQueued(out));
	CHECK(out == "queued");
}
