#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>

#include "../../src/draft_editor.h"

using draft_editor::Draft;
using draft_editor::Event;

namespace {

// Feed a string, returning the last event.
Event Type(Draft& d, const std::string& s)
{
	Event e = Event::kNone;
	for (const char c : s) e = d.Feed(c);
	return e;
}

} // namespace

TEST_CASE("typing inserts at the cursor")
{
	Draft d;
	CHECK(Type(d, "hello") == Event::kChanged);
	CHECK(d.Text() == "hello");
	CHECK(d.CursorByte() == 5u);
	CHECK(d.CursorCols() == 5u);
}

TEST_CASE("Enter and Tab both submit, but not an empty draft")
{
	Draft d;
	// An empty draft must not submit: a stray Enter while watching a
	// turn would otherwise queue nothing and look like a glitch.
	CHECK(d.Feed('\r') == Event::kNone);
	CHECK(d.Feed('\t') == Event::kNone);
	Type(d, "go");
	CHECK(d.Feed('\r') == Event::kSubmit);
	CHECK(d.Feed('\t') == Event::kSubmit);
}

TEST_CASE("backspace erases before the cursor")
{
	Draft d;
	Type(d, "abc");
	CHECK(d.Feed(0x7f) == Event::kChanged);
	CHECK(d.Text() == "ab");
	d.Feed(0x08);
	CHECK(d.Text() == "a");
	d.Feed(0x7f);
	CHECK(d.Text().empty());
	// Backspace on empty is inert, not a submit or cancel.
	CHECK(d.Feed(0x7f) == Event::kNone);
}

TEST_CASE("arrow keys move the cursor and insertion follows it")
{
	Draft d;
	Type(d, "ac");
	Type(d, "\x1b[D");            // left
	CHECK(d.CursorByte() == 1u);
	Type(d, "b");
	CHECK(d.Text() == "abc");
	CHECK(d.CursorByte() == 2u);
	Type(d, "\x1b[C");            // right
	CHECK(d.CursorByte() == 3u);
	// Moving past either end is clamped, not wrapped.
	Type(d, "\x1b[C\x1b[C");
	CHECK(d.CursorByte() == 3u);
	Type(d, "\x1b[D\x1b[D\x1b[D\x1b[D");
	CHECK(d.CursorByte() == 0u);
}

TEST_CASE("an escape sequence split across reads is still understood")
{
	// read() returns whatever has arrived, so a sequence can arrive one
	// byte at a time. Assembling across calls is the whole reason Feed
	// is byte-at-a-time.
	Draft d;
	Type(d, "ab");
	CHECK(d.Feed('\x1b') == Event::kNone);
	CHECK(d.Feed('[')    == Event::kNone);
	CHECK(d.Feed('D')    == Event::kChanged);
	CHECK(d.CursorByte() == 1u);
}

TEST_CASE("home, end and delete work in both encodings")
{
	Draft d;
	Type(d, "abc");
	Type(d, "\x1b[H");  CHECK(d.CursorByte() == 0u);
	Type(d, "\x1b[F");  CHECK(d.CursorByte() == 3u);
	Type(d, "\x1b[1~"); CHECK(d.CursorByte() == 0u);
	Type(d, "\x1b[4~"); CHECK(d.CursorByte() == 3u);
	// Delete-forward at the end does nothing; from the start it eats.
	Type(d, "\x1b[3~"); CHECK(d.Text() == "abc");
	Type(d, "\x1b[H\x1b[3~");
	CHECK(d.Text() == "bc");
}

TEST_CASE("emacs control keys match readline habits")
{
	Draft d;
	Type(d, "hello world");
	d.Feed(0x01);                 // Ctrl+A
	CHECK(d.CursorByte() == 0u);
	d.Feed(0x05);                 // Ctrl+E
	CHECK(d.CursorByte() == 11u);
	d.Feed(0x17);                 // Ctrl+W erases a word
	CHECK(d.Text() == "hello ");
	d.Feed(0x0b);                 // Ctrl+K to end of line
	CHECK(d.Text() == "hello ");
	d.Feed(0x15);                 // Ctrl+U clears
	CHECK(d.Text().empty());
	// Ctrl+U on an already-empty draft means "abandon", not "clear".
	CHECK(d.Feed(0x15) == Event::kCancel);
}

TEST_CASE("word erase skips trailing separators first")
{
	Draft d;
	Type(d, "fix the   bug");
	d.Feed(0x17);
	CHECK(d.Text() == "fix the   ");
	d.Feed(0x17);
	CHECK(d.Text() == "fix ");
}

TEST_CASE("a multi-byte character is inserted and erased whole")
{
	Draft d;
	Type(d, "a\xE2\x9C\x93");          // "a" + U+2713
	CHECK(d.Text() == "a\xE2\x9C\x93");
	CHECK(d.CursorByte() == 4u);
	// One column per the check mark, so two columns in total.
	CHECK(d.CursorCols() == 2u);
	d.Feed(0x7f);
	CHECK(d.Text() == "a");
	CHECK(d.CursorByte() == 1u);
}

TEST_CASE("cursor movement steps over a whole multi-byte character")
{
	Draft d;
	Type(d, "\xE2\x9C\x93\xE2\x9C\x93");   // two 3-byte characters
	CHECK(d.CursorByte() == 6u);
	Type(d, "\x1b[D");
	CHECK(d.CursorByte() == 3u);           // not 5
	Type(d, "\x1b[D");
	CHECK(d.CursorByte() == 0u);
	Type(d, "\x1b[C");
	CHECK(d.CursorByte() == 3u);
}

TEST_CASE("keys the caller owns are passed through, not swallowed")
{
	Draft d;
	Type(d, "text");
	// Ctrl+X (amend) and Ctrl+C must reach the turn-cancel logic.
	CHECK(d.Feed('\x18') == Event::kPassThrough);
	CHECK(d.PassedThrough() == '\x18');
	CHECK(d.Feed('\x03') == Event::kPassThrough);
	// The text is untouched by a passed-through key.
	CHECK(d.Text() == "text");
}

TEST_CASE("a bare ESC is passed through rather than eaten")
{
	Draft d;
	Type(d, "x");
	CHECK(d.Feed('\x1b') == Event::kNone);  // might begin a sequence
	// ...but the next byte proves it was not a CSI, so it surfaces.
	CHECK(d.Feed('q') == Event::kPassThrough);
	CHECK(d.Text() == "x");
}

TEST_CASE("unknown CSI sequences are ignored without corrupting the text")
{
	Draft d;
	Type(d, "keep");
	Type(d, "\x1b[A");          // up: no history here
	Type(d, "\x1b[B");          // down
	Type(d, "\x1b[200~");       // bracketed-paste marker
	Type(d, "\x1b[<0;1;1M");    // a mouse report
	CHECK(d.Text() == "keep");
	CHECK(d.CursorByte() == 4u);
}

TEST_CASE("Clear resets text, cursor and partial escape state")
{
	Draft d;
	Type(d, "abc");
	d.Feed('\x1b');             // mid-sequence
	d.Clear();
	CHECK(d.Empty());
	CHECK(d.CursorByte() == 0u);
	// The dangling ESC must not make the next byte vanish.
	CHECK(d.Feed('z') == Event::kChanged);
	CHECK(d.Text() == "z");
}
