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
