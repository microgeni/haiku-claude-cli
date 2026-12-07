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

// The collector is process-wide and End() deliberately keeps an
// unfinished draft, so each case starts by emptying it rather than
// inheriting whatever the previous one left behind.
void Fresh()
{
	turn_queue::End();
	std::string discard;
	turn_queue::TakeDraft(discard);
	while (turn_queue::TakeQueued(discard)) {}
}

} // namespace

TEST_CASE("nothing is collected unless a turn is open")
{
	Fresh();
	turn_queue::End();
	CHECK(turn_queue::Feed('a') == Action::kIgnored);
	CHECK(turn_queue::Draft().empty());
}

TEST_CASE("typing during a turn builds a draft, Tab completes it")
{
	Fresh();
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
	Fresh();
	turn_queue::Begin();
	CHECK(turn_queue::Feed('\t') == Action::kIgnored);
	CHECK_FALSE(turn_queue::HasQueued());
	turn_queue::End();
}

TEST_CASE("backspace erases, and erases a UTF-8 character whole")
{
	Fresh();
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
	Fresh();
	turn_queue::Begin();
	// Esc and Ctrl+X are handled by EscInterruptGuard; CR/LF are not
	// a queue gesture. None may pollute the draft.
	for (const char c : { '\x1b', '\x18', '\r', '\n', '\x03' })
		CHECK(turn_queue::Feed(c) == Action::kIgnored);
	CHECK(turn_queue::Draft().empty());
	turn_queue::End();
}

TEST_CASE("an unfinished draft is never sent, but is kept for the prompt")
{
	Fresh();
	turn_queue::Begin();
	FeedAll("half typed");
	turn_queue::End();
	// Never completed with Enter, so it was never asked to be sent.
	std::string out;
	CHECK_FALSE(turn_queue::TakeQueued(out));
	// But it is still the user's text: the REPL takes it to seed the
	// prompt, and taking it leaves nothing behind.
	std::string draft;
	REQUIRE(turn_queue::TakeDraft(draft));
	CHECK(draft == "half typed");
	CHECK(turn_queue::Draft().empty());
	CHECK_FALSE(turn_queue::TakeDraft(draft));
	CHECK(draft == "half typed");   // left alone when there is nothing
}

TEST_CASE("an unfinished draft carries into a turn that starts straight away")
{
	Fresh();
	// A queued message starts the next turn without the prompt going
	// back to libedit, so nobody calls TakeDraft() in between.
	turn_queue::Begin();
	FeedAll("first");
	turn_queue::Feed('\r');
	FeedAll("still typ");
	turn_queue::End();
	// Closed: keystrokes are not collected, and the draft is untouched.
	CHECK(turn_queue::Feed('x') == Action::kIgnored);

	turn_queue::Begin();
	CHECK(turn_queue::Draft() == "still typ");
	CHECK(FeedAll("ing") == Action::kBuffered);
	CHECK(turn_queue::Draft() == "still typing");
	turn_queue::End();

	std::string out;
	REQUIRE(turn_queue::TakeQueued(out));
	CHECK(out == "first");
	REQUIRE(turn_queue::TakeDraft(out));
	CHECK(out == "still typing");
}

TEST_CASE("a half-received escape sequence does not outlive the turn")
{
	Fresh();
	turn_queue::Begin();
	FeedAll("ab");
	turn_queue::Feed('\x1b');           // the rest never arrives
	turn_queue::End();
	turn_queue::Begin();
	// Would be eaten as the sequence's second byte without the reset.
	CHECK(turn_queue::Feed('c') == Action::kBuffered);
	CHECK(turn_queue::Draft() == "abc");
	turn_queue::End();
	std::string out;
	REQUIRE(turn_queue::TakeDraft(out));
}

TEST_CASE("a completed draft survives into the next turn")
{
	Fresh();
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
	Fresh();
	turn_queue::Begin();
	for (int i = 0; i < 9000; ++i) turn_queue::Feed('x');
	CHECK(turn_queue::Draft().size() <= 4096u);
	turn_queue::End();
}

TEST_CASE("several drafts queue up and come back in order")
{
	Fresh();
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
	Fresh();
	turn_queue::Begin();
	turn_queue::Enqueue("a whole line");
	turn_queue::Enqueue("");            // empty is not a message
	CHECK(turn_queue::QueuedCount() == 1u);
	std::string out;
	REQUIRE(turn_queue::TakeQueued(out));
	CHECK(out == "a whole line");
	turn_queue::End();
}

TEST_CASE("ending a turn keeps the queue and the draft apart")
{
	Fresh();
	turn_queue::Begin();
	FeedAll("queued"); turn_queue::Feed('\t');
	FeedAll("half typed");
	turn_queue::End();
	// The completed one is a message; the uncompleted one is not.
	CHECK(turn_queue::QueuedCount() == 1u);
	std::string out;
	REQUIRE(turn_queue::TakeQueued(out));
	CHECK(out == "queued");
	CHECK_FALSE(turn_queue::TakeQueued(out));
	REQUIRE(turn_queue::TakeDraft(out));
	CHECK(out == "half typed");
}
