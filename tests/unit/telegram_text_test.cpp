// Unit tests for the Telegram message-splitting rules.
//
// These cover the three things that were wrong before the splitter existed:
// cuts landing inside a UTF-8 sequence, cuts landing inside a code fence,
// and pieces exceeding what Telegram will accept.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/telegram_text.h"

#include <string>
#include <vector>

using telegram_text::kChunkBudget;
using telegram_text::IsFenceLine;
using telegram_text::SplitForTelegram;
using telegram_text::Utf8Floor;

namespace {

// Every byte of a well-formed UTF-8 string is either ASCII or part of a
// sequence that starts with a lead byte and is followed by the right number
// of continuation bytes. A torn codepoint shows up as a string that either
// starts with a continuation byte or ends mid-sequence.
bool WellFormedUtf8(const std::string& s)
{
	std::size_t i = 0;
	while (i < s.size()) {
		const unsigned char c = static_cast<unsigned char>(s[i]);
		std::size_t len = 0;
		if      ((c & 0x80) == 0x00) len = 1;
		else if ((c & 0xE0) == 0xC0) len = 2;
		else if ((c & 0xF0) == 0xE0) len = 3;
		else if ((c & 0xF8) == 0xF0) len = 4;
		else return false; // continuation byte or invalid lead
		if (i + len > s.size()) return false; // truncated sequence
		for (std::size_t k = 1; k < len; ++k) {
			if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80)
				return false;
		}
		i += len;
	}
	return true;
}

// Count of ``` fence lines; a balanced piece has an even number.
int FenceCount(const std::string& s)
{
	int count = 0;
	std::size_t pos = 0;
	while (pos <= s.size()) {
		const std::size_t nl = s.find('\n', pos);
		const std::string line = s.substr(pos, nl == std::string::npos
			? std::string::npos : nl - pos + 1);
		if (IsFenceLine(line)) ++count;
		if (nl == std::string::npos) break;
		pos = nl + 1;
	}
	return count;
}

} // namespace

TEST_CASE("Utf8Floor never lands inside a multibyte sequence")
{
	// "é" is two bytes (0xC3 0xA9); "€" three; "𝄞" four.
	const std::string s = "aé€𝄞b";

	// Cutting at every offset must yield a well-formed prefix.
	for (std::size_t i = 0; i <= s.size(); ++i) {
		const std::string prefix = s.substr(0, Utf8Floor(s, i));
		CHECK(WellFormedUtf8(prefix));
	}

	// Past the end clamps to the end rather than overrunning.
	CHECK(Utf8Floor(s, s.size() + 10) == s.size());
	// An ASCII boundary is already a boundary and must not move.
	CHECK(Utf8Floor(s, 1) == 1);
}

TEST_CASE("IsFenceLine recognises fences, with or without indent")
{
	CHECK(IsFenceLine("```"));
	CHECK(IsFenceLine("```cpp\n"));
	CHECK(IsFenceLine("   ```\n"));
	CHECK(IsFenceLine("\t```\n"));

	CHECK_FALSE(IsFenceLine(""));
	CHECK_FALSE(IsFenceLine("\n"));
	CHECK_FALSE(IsFenceLine("``\n"));       // only two backticks
	CHECK_FALSE(IsFenceLine("text ```\n")); // not at line start
}

TEST_CASE("empty input produces no messages")
{
	CHECK(SplitForTelegram("").empty());
}

TEST_CASE("short text is passed through as a single piece")
{
	const auto pieces = SplitForTelegram("hello world");
	REQUIRE(pieces.size() == 1);
	CHECK(pieces[0] == "hello world");
}

TEST_CASE("every piece stays within Telegram's budget")
{
	// A long run of lines, none individually oversized.
	std::string text;
	for (int i = 0; i < 2000; ++i) text += "line " + std::to_string(i) + "\n";

	const auto pieces = SplitForTelegram(text);
	REQUIRE(pieces.size() > 1); // must actually have split
	for (const auto& p : pieces) {
		// The budget plus the "\n```" a fence close can add.
		CHECK(p.size() <= kChunkBudget + 4);
	}
}

TEST_CASE("splitting never tears a codepoint, even with no line breaks")
{
	// One enormous line of multibyte characters: forces the mid-line hard
	// split, which is the path most likely to cut inside a sequence.
	std::string text;
	while (text.size() < kChunkBudget * 3) text += "é€𝄞";

	const auto pieces = SplitForTelegram(text);
	REQUIRE(pieces.size() > 1);
	for (const auto& p : pieces) {
		CHECK(WellFormedUtf8(p));
		CHECK(p.size() <= kChunkBudget + 4);
	}

	// Nothing may be lost or duplicated by the split.
	std::string rejoined;
	for (const auto& p : pieces) rejoined += p;
	CHECK(rejoined == text);
}

TEST_CASE("a code block split across pieces stays balanced")
{
	// A fence whose body is far longer than one message.
	std::string text = "before\n```cpp\n";
	for (int i = 0; i < 1500; ++i) text += "    int x" + std::to_string(i) + ";\n";
	text += "```\nafter\n";

	const auto pieces = SplitForTelegram(text);
	REQUIRE(pieces.size() > 1);

	for (const auto& p : pieces) {
		// Each message must open and close its own fences, so that none
		// renders as a block dangling into the next message.
		CHECK(FenceCount(p) % 2 == 0);
		CHECK(p.size() <= kChunkBudget + 4);
	}
}

TEST_CASE("text outside a fence is not given one")
{
	std::string text;
	for (int i = 0; i < 2000; ++i) text += "plain line " + std::to_string(i) + "\n";

	const auto pieces = SplitForTelegram(text);
	REQUIRE(pieces.size() > 1);
	for (const auto& p : pieces) CHECK(FenceCount(p) == 0);
}

TEST_CASE("a line break is preferred over cutting mid-line")
{
	// Lines are short, so each piece should end on a newline rather than
	// in the middle of a line.
	std::string text;
	for (int i = 0; i < 2000; ++i) text += "0123456789\n";

	const auto pieces = SplitForTelegram(text);
	REQUIRE(pieces.size() > 1);
	for (std::size_t i = 0; i + 1 < pieces.size(); ++i) {
		CHECK(pieces[i].back() == '\n');
	}
}

TEST_CASE("content is preserved across a plain split")
{
	std::string text;
	for (int i = 0; i < 2000; ++i) text += "line " + std::to_string(i) + "\n";

	std::string rejoined;
	for (const auto& p : SplitForTelegram(text)) rejoined += p;
	CHECK(rejoined == text);
}
