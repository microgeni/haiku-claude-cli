#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>
#include <vector>

#include "../../src/cli_layout.h"
#include "../../src/md_text.h"

// Every tool row's leading glyph must be a single-column BMP symbol.
// Both halves matter:
//
//   Font coverage — Haiku's Terminal has no glyphs for astral-plane
//   emoji (U+1F300+); an earlier table used 📖/💻/👥 and printed
//   nothing at all. This test fails on any 4-byte sequence.
//
//   Alignment — one column per glyph plus one separator space makes
//   every glyph cell exactly two columns, so stacked rows align.
namespace {

// Decode the first codepoint of `s`, and report how many bytes it used.
uint32_t FirstCodepoint(const std::string& s, size_t& len)
{
	if (s.empty()) { len = 0; return 0; }
	const auto c = static_cast<unsigned char>(s[0]);
	if (c < 0x80)              { len = 1; return c; }
	if ((c & 0xE0) == 0xC0)    { len = 2; return c & 0x1Fu; }
	if ((c & 0xF0) == 0xE0)    { len = 3; return c & 0x0Fu; }
	if ((c & 0xF8) == 0xF0) {
		len = 4;
		uint32_t cp = c & 0x07u;
		for (size_t k = 1; k < 4 && k < s.size(); ++k)
			cp = (cp << 6) | (static_cast<unsigned char>(s[k]) & 0x3Fu);
		return cp;
	}
	len = 1;
	return 0xFFFD;
}

// Strip SGR escapes so the glyph is the first thing in the string.
std::string Plain(const std::string& s)
{
	std::string out;
	bool inEsc = false;
	for (const char ch : s) {
		if (inEsc) { if (ch == 'm') inEsc = false; continue; }
		if (ch == '\x1b') { inEsc = true; continue; }
		out += ch;
	}
	return out;
}

const std::vector<const char*> kAllTools = {
	"Read", "Write", "Edit", "Bash", "ReadOnlyShell", "Glob", "Grep",
	"Query", "WebFetch", "WebSearch", "Task", "StartTask", "TaskStatus",
	"Skill", "WriteSkill", "TodoRead", "TodoWrite", "ReadAttr",
	"WriteAttr", "IndexAttr", "Ask", "Assign", "Report",
	"SomeToolThatDoesNotExist", // must fall back to an in-block glyph
};

} // namespace

TEST_CASE("every tool glyph is a renderable single-column BMP symbol")
{
	cli_layout::SetColorEnabled(false);
	for (const char* tool : kAllTools) {
		const std::string row = Plain(cli_layout::ToolRow(tool, "", 0.0, true, ""));
		size_t         len = 0;
		const uint32_t cp  = FirstCodepoint(row, len);
		CHECK_MESSAGE(len <= 3,
			"glyph for " << tool << " is astral-plane; Haiku renders it blank");
		CHECK_MESSAGE(cp < 0x1F300,
			"glyph for " << tool << " is an emoji codepoint");
		// The glyph itself must be exactly one column wide.
		CHECK_MESSAGE(md::DisplayCols(row.substr(0, len)) == 1u,
			"glyph for " << tool << " is not single-width");
	}
}

TEST_CASE("the failure mark keeps the glyph column")
{
	cli_layout::SetColorEnabled(false);
	const std::string row = Plain(cli_layout::ToolRow("Bash", "", 0.0, false, "exit 1"));
	size_t         len = 0;
	const uint32_t cp  = FirstCodepoint(row, len);
	CHECK(len <= 3);
	CHECK(cp < 0x1F300);
	CHECK(md::DisplayCols(row.substr(0, len)) == 1u);
}

TEST_CASE("every row's tool name starts at the same column")
{
	cli_layout::SetColorEnabled(false);
	// Byte offsets differ ("$" is 1 byte, "▤" is 3), so the invariant
	// is about display columns, not bytes.
	size_t expected = 0;
	for (const char* tool : kAllTools) {
		const std::string row  = Plain(cli_layout::ToolRow(tool, "", 0.0, true, ""));
		const size_t      at   = row.find(tool);
		REQUIRE(at != std::string::npos);
		const size_t      cols = md::DisplayCols(row.substr(0, at));
		if (expected == 0) expected = cols;
		CHECK_MESSAGE(cols == expected,
			"tool name for " << tool << " starts at column " << cols
			<< ", expected " << expected);
	}
	// Glyph cell is one column of glyph plus one separator space.
	CHECK(expected == 2u);
}

TEST_CASE("durations below 0.1s are omitted as noise")
{
	cli_layout::SetColorEnabled(false);
	CHECK(Plain(cli_layout::ToolRow("Read", "x", 0.05, true, "")).find('s')
	      == std::string::npos);
	CHECK(Plain(cli_layout::ToolRow("Read", "x", 0.25, true, "")).find("0.2s")
	      != std::string::npos);
}

TEST_CASE("classic layout is the default so piped output is unchanged")
{
	// Nothing has called SetLayout in this test case's process yet
	// beyond the colour toggles above.
	cli_layout::SetLayout(cli_layout::Layout::Classic);
	CHECK_FALSE(cli_layout::IsModern());
	cli_layout::SetLayout(cli_layout::LayoutFromString("modern"));
	CHECK(cli_layout::IsModern());
	cli_layout::SetLayout(cli_layout::LayoutFromString("classic"));
	CHECK_FALSE(cli_layout::IsModern());
	// Unknown and empty both mean modern.
	cli_layout::SetLayout(cli_layout::LayoutFromString("nonsense"));
	CHECK(cli_layout::IsModern());
}

TEST_CASE("the reasoning title is dropped when it is the whole reasoning")
{
	cli_layout::SetColorEnabled(false);
	// Title == entire text: printing it would just repeat the block.
	const std::string whole = cli_layout::ThoughtLine(3.0, "Planning the change");
	CHECK(whole.find("Planning the change") == std::string::npos);
	// Title is a heading over further text: worth showing.
	const std::string titled =
		cli_layout::ThoughtLine(3.0, "**Planning the change** Then do it.");
	CHECK(titled.find("Planning the change") != std::string::npos);
}

TEST_CASE("separator width is fixed, never the terminal width")
{
	cli_layout::SetColorEnabled(false);
	// 40 box-drawing chars at 3 bytes each.
	CHECK(cli_layout::Separator(true).size() == 40u * 3u);
	CHECK(cli_layout::Separator(false).size() == 40u * 3u);
}

// ── status row ─────────────────────────────────────────────────────

namespace {

cli_layout::StatusInfo SampleStatus()
{
	cli_layout::StatusInfo info;
	info.model         = "claude-sonnet-4-5-20250929";
	info.turnCount     = 7;
	info.sessionInput  = 48000;
	info.sessionOutput = 3400;
	info.contextTokens = 68000;
	info.contextWindow = 200000;
	info.cwd           = "~/Code/haiku-claude-cli";
	info.gitBranch     = "dev";
	return info;
}

} // namespace

TEST_CASE("the status row never exceeds the terminal width")
{
	cli_layout::SetColorEnabled(false);
	const auto info = SampleStatus();
	// Every width from cramped to generous: a row wider than the
	// terminal wraps and corrupts the fixed-bottom status frame, so
	// this is the invariant that matters most.
	for (int width = 20; width <= 200; ++width) {
		const std::string row = cli_layout::StatusRow(info, width);
		CHECK_MESSAGE(md::DisplayCols(row) <= static_cast<size_t>(width),
			"row of " << md::DisplayCols(row) << " cols at width " << width);
	}
}

TEST_CASE("the status row never exceeds its width with colour on")
{
	cli_layout::SetColorEnabled(true);
	const auto info = SampleStatus();
	for (int width = 20; width <= 200; ++width) {
		const std::string row = cli_layout::StatusRow(info, width);
		CHECK(md::DisplayCols(Plain(row)) <= static_cast<size_t>(width));
	}
	cli_layout::SetColorEnabled(false);
}

TEST_CASE("the model is the one segment that never drops")
{
	cli_layout::SetColorEnabled(false);
	const auto info = SampleStatus();
	for (int width = 20; width <= 200; ++width) {
		const std::string row = cli_layout::StatusRow(info, width);
		CHECK_MESSAGE(row.find("sonnet-4-5") != std::string::npos,
			"model missing at width " << width);
	}
}

TEST_CASE("the model name loses its vendor prefix and build date")
{
	cli_layout::SetColorEnabled(false);
	const std::string row = cli_layout::StatusRow(SampleStatus(), 120);
	CHECK(row.find("sonnet-4-5") != std::string::npos);
	CHECK(row.find("claude-")    == std::string::npos);
	CHECK(row.find("20250929")   == std::string::npos);
}

TEST_CASE("segments appear as the terminal gets wider, never the reverse")
{
	cli_layout::SetColorEnabled(false);
	const auto info = SampleStatus();
	// Monotonicity: once a piece of information is on screen it must
	// stay on screen at every greater width. A version that chose the
	// key hints independently of the left segments showed *less* at 80
	// columns than at 60, which is disorienting as a window is dragged.
	const std::vector<std::string> markers = {
		"sonnet-4-5", "34%", "turn 7", "48k", "68k/200k",
		"haiku-claude-cli", "(dev)", "/ commands",
	};
	for (const auto& marker : markers) {
		int firstSeen = -1;
		for (int width = 20; width <= 200; ++width) {
			const bool present =
				cli_layout::StatusRow(info, width).find(marker) != std::string::npos;
			if (present && firstSeen < 0) firstSeen = width;
			if (firstSeen >= 0)
				CHECK_MESSAGE(present, "'" << marker << "' appeared at width "
					<< firstSeen << " but is gone again at " << width);
		}
	}
}

TEST_CASE("an unknown context window hides the gauge rather than guessing")
{
	cli_layout::SetColorEnabled(false);
	auto info = SampleStatus();
	info.contextWindow = 0;
	const std::string row = cli_layout::StatusRow(info, 160);
	CHECK(row.find("%") == std::string::npos);
	CHECK(row.find("[") == std::string::npos);
}

TEST_CASE("key hints describe the state, and only real affordances")
{
	cli_layout::SetColorEnabled(false);
	const std::string idle = cli_layout::KeyHints(false);
	const std::string busy = cli_layout::KeyHints(true);
	CHECK(idle.find("/ commands") != std::string::npos);
	CHECK(busy.find("ctrl+c")     != std::string::npos);
	CHECK(idle != busy);
	// "@ files" and "! shell" are hermes features this CLI lacks;
	// advertising them would be a promise the prompt cannot keep.
	CHECK(idle.find("@") == std::string::npos);
	CHECK(idle.find("!") == std::string::npos);
}

TEST_CASE("badges survive even when every optional segment is dropped")
{
	cli_layout::SetColorEnabled(false);
	auto info = SampleStatus();
	info.badges = "PLAN";
	// Live mode state must not be squeezed out by accounting detail.
	for (int width = 40; width <= 200; ++width) {
		const std::string row = cli_layout::StatusRow(info, width);
		CHECK_MESSAGE(row.find("PLAN") != std::string::npos,
			"badge missing at width " << width);
	}
}

TEST_CASE("a queued-message count is never squeezed out")
{
	cli_layout::SetColorEnabled(false);
	auto info = SampleStatus();
	info.queued = 2;
	// Work the user has handed over and is relying on being sent must
	// not become invisible on a narrow terminal.
	for (int width = 40; width <= 200; ++width) {
		const std::string row = cli_layout::StatusRow(info, width);
		CHECK_MESSAGE(row.find("2 queued") != std::string::npos,
			"queue count missing at width " << width);
	}
}

TEST_CASE("the queue count is absent when nothing is queued")
{
	cli_layout::SetColorEnabled(false);
	auto info = SampleStatus();
	info.queued = 0;
	CHECK(cli_layout::StatusRow(info, 120).find("queued") == std::string::npos);
}
