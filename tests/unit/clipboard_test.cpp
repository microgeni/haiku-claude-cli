// Clipboard contract test.
//
// Copy is only useful if other applications can read what we put there.
// Haiku's convention — what StyledEdit, Terminal and BTextView::Paste all
// expect — is a "text/plain" field of type B_MIME_TYPE in the clipboard
// message. Getting the name or the type code wrong still "works" in the
// sense that the data is stored and Commit() succeeds; it just cannot be
// pasted anywhere, which is a silent failure that no amount of staring at
// the copy code reveals.
//
// So this test asserts the round trip the way a *reader* does it, and
// specifically checks that BTextView — the actual consumer, via Paste —
// gets the text back.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>

#include <Application.h>
#include <Clipboard.h>
#include <Message.h>
#include <Rect.h>
#include <TextView.h>

namespace {

// be_clipboard is created by BApplication, so the tests need one. It is
// never Run(), only constructed — enough for the clipboard and for
// off-screen BTextViews.
struct AppFixture {
	BApplication app { "application/x-vnd.claude-clipboard-test" };
};

// Write exactly as ChatTabView::_ToClipboard does.
bool PutOnClipboard(const std::string& text)
{
	if (be_clipboard == nullptr || !be_clipboard->Lock()) return false;
	bool ok = false;
	be_clipboard->Clear();
	if (BMessage* clip = be_clipboard->Data()) {
		clip->AddData("text/plain", B_MIME_TYPE, text.data(), text.size());
		ok = (be_clipboard->Commit() == B_OK);
	}
	be_clipboard->Unlock();
	return ok;
}

// Read the way every other Haiku application does.
std::string ReadClipboard()
{
	std::string out;
	if (be_clipboard == nullptr || !be_clipboard->Lock()) return out;
	if (BMessage* clip = be_clipboard->Data()) {
		const char* data = nullptr;
		ssize_t len = 0;
		if (clip->FindData("text/plain", B_MIME_TYPE,
		        reinterpret_cast<const void**>(&data), &len) == B_OK
		    && data != nullptr && len > 0) {
			out.assign(data, static_cast<size_t>(len));
		}
	}
	be_clipboard->Unlock();
	return out;
}

} // namespace


TEST_CASE("clipboard round-trips under the name other apps read")
{
	AppFixture fixture;

	const std::string source =
		"#include <stdio.h>\n"
		"int main() {\n"
		"\tprintf(\"hi\\n\");\n"
		"\treturn 0;\n"
		"}\n";

	REQUIRE(PutOnClipboard(source));
	CHECK(ReadClipboard() == source);
}


TEST_CASE("a BTextView can paste what we copied")
{
	// The end-to-end check that matters: BTextView::Paste is the consumer
	// on the other side of a copy, in this app and in others.
	AppFixture fixture;

	const std::string source = "copy me into another window";
	REQUIRE(PutOnClipboard(source));

	BTextView view(BRect(0, 0, 100, 100), "sink", BRect(0, 0, 100, 100),
	               B_FOLLOW_NONE, B_WILL_DRAW);
	view.MakeEditable(true);
	view.Paste(be_clipboard);

	CHECK(std::string(view.Text()) == source);
}


TEST_CASE("copying replaces the previous contents rather than appending")
{
	// Clear() before AddData is what makes this true. Without it the
	// message accumulates repeated "text/plain" fields and readers take
	// the first — so the clipboard would appear frozen on the first thing
	// ever copied.
	AppFixture fixture;

	REQUIRE(PutOnClipboard("first"));
	CHECK(ReadClipboard() == "first");

	REQUIRE(PutOnClipboard("second"));
	CHECK(ReadClipboard() == "second");
}


TEST_CASE("text with embedded newlines and tabs survives intact")
{
	// Code blocks are the main thing being copied, and they are mostly
	// whitespace structure. A length-carrying AddData preserves it; a
	// null-terminated string API would not.
	AppFixture fixture;

	const std::string gnarly = "a\tb\n\n  indented\n\ttabbed\r\nmixed\n";
	REQUIRE(PutOnClipboard(gnarly));
	CHECK(ReadClipboard() == gnarly);
}
