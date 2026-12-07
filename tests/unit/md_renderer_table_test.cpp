// The rendered geometry of a markdown table with non-ASCII content.
//
// This drives the REAL MdRenderer into a REAL BTextView — no mock — and
// then measures what a reader would see. The failure it pins down: column
// widths computed in bytes padded "å" (two bytes, one column) a space too
// wide, so a Swedish or Japanese word in any cell pushed every border to
// its right out of line; byte-wise truncation could also slice a UTF-8
// sequence and ship mojibake. A table is ALIGNED exactly when every line
// of its block spans the same number of display columns in a fixed font
// — which is precisely md::DisplayCols, tested separately against known
// widths, so the two tests cannot both be wrong the same way.
//
// Also here: thematic breaks, because the renderer used to match five
// literal spellings and "----------" rendered as a line of dashes.
//
// Haiku-only: BTextView needs app_server, like tab_move_test did.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <Application.h>
#include <TextView.h>

#include <sstream>
#include <string>
#include <vector>

#include "md_renderer.h"
#include "md_text.h"

namespace {

struct AppFixture {
	BApplication app { "application/x-vnd.claude-mdtable-test" };
};
AppFixture sApp;

// Render markdown through the real pipeline and hand back the view text.
std::string Render(const std::string& markdown)
{
	BTextView* view = new BTextView("md");
	{
		md::MdRenderer renderer(view);
		renderer.SetAutoScroll(false);
		std::istringstream in(markdown);
		std::string line;
		while (std::getline(in, line))
			renderer.Write(line + "\n");
		renderer.Flush();
	}
	std::string out = view->Text();
	delete view;
	return out;
}

std::vector<std::string> Lines(const std::string& text)
{
	std::vector<std::string> out;
	std::istringstream in(text);
	std::string line;
	while (std::getline(in, line)) out.push_back(line);
	return out;
}

bool IsTableLine(const std::string& line)
{
	// Any line of the box: borders or cell rows.
	return line.find("\xE2\x94\x82") != std::string::npos    // │
	    || line.find("\xE2\x94\x8C") != std::string::npos    // ┌
	    || line.find("\xE2\x94\x94") != std::string::npos    // └
	    || line.find("\xE2\x95\x9E") != std::string::npos;   // ╞
}

} // namespace


TEST_CASE("a table with Swedish, Japanese and emoji cells stays aligned")
{
	const std::string text = Render(
		"| Namn | Spr\xC3\xA5k | M\xC3\xA4rke |\n"
		"|---|---|---|\n"
		"| \xC3\x85sa \xC3\x96str\xC3\xB6m | svenska | \xE2\x86\x92 |\n"
		"| \xE7\x94\xB0\xE4\xB8\xAD | \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"
		" | \xF0\x9F\x8E\x89 |\n"
		"| Bob | english | none |\n"
		"\n");

	std::vector<size_t> widths;
	for (const std::string& line : Lines(text))
		if (IsTableLine(line)) widths.push_back(md::DisplayCols(line));

	// The whole box arrived: top border, header, separator, three body
	// rows with separators between them, bottom border.
	REQUIRE(widths.size() >= 7);
	// And every single line of it spans the same number of columns.
	for (size_t i = 1; i < widths.size(); ++i) {
		CAPTURE(i);
		CHECK(widths[i] == widths[0]);
	}

	// The cells came through whole — no byte-truncation mojibake.
	CHECK(text.find("\xC3\x85sa \xC3\x96str\xC3\xB6m") != std::string::npos);
	CHECK(text.find("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E") != std::string::npos);
}


TEST_CASE("an all-ASCII table is aligned too (the case bytes got right)")
{
	const std::string text = Render(
		"| a | long header |\n"
		"|---|---|\n"
		"| one | x |\n"
		"| two | yy |\n"
		"\n");
	std::vector<size_t> widths;
	for (const std::string& line : Lines(text))
		if (IsTableLine(line)) widths.push_back(md::DisplayCols(line));
	REQUIRE(widths.size() >= 5);
	for (size_t i = 1; i < widths.size(); ++i)
		CHECK(widths[i] == widths[0]);
}


TEST_CASE("long dash runs render as a rule, not as literal dashes")
{
	const std::string text = Render("before\n----------\nafter\n");
	// The literal dashes must be gone…
	CHECK(text.find("----------") == std::string::npos);
	// …replaced by a run of U+2500 box-drawing horizontals.
	CHECK(text.find("\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80\xE2\x94\x80")
	      != std::string::npos);
}


TEST_CASE("a table separator is not mistaken for a rule")
{
	// |---|---| inside a table must still begin a header split, which
	// shows up as the double-line separator in the box output.
	const std::string text = Render(
		"| h1 | h2 |\n"
		"|---|---|\n"
		"| a | b |\n"
		"\n");
	CHECK(text.find("\xE2\x95\x9E") != std::string::npos);   // ╞
}


TEST_CASE("bold and code in cells render without their markers, aligned")
{
	const std::string text = Render(
		"| Status | Namn |\n"
		"|---|---|\n"
		"| **klar** | `build.sh` |\n"
		"| nej | x |\n"
		"\n");

	// The markers are consumed…
	CHECK(text.find("**") == std::string::npos);
	CHECK(text.find('`') == std::string::npos);
	// …the content survives…
	CHECK(text.find("klar") != std::string::npos);
	CHECK(text.find("build.sh") != std::string::npos);
	// …and every table line still spans the same display columns.
	std::vector<size_t> widths;
	for (const std::string& line : Lines(text))
		if (IsTableLine(line)) widths.push_back(md::DisplayCols(line));
	REQUIRE(widths.size() >= 5);
	for (size_t i = 1; i < widths.size(); ++i) {
		CAPTURE(i);
		CHECK(widths[i] == widths[0]);
	}
}


TEST_CASE("a table wider than the view wraps its cells, aligned")
{
	// The classic constructor gives the view real bounds, so the fit
	// logic sees a genuine width instead of the headless "no limit".
	BRect frame(0, 0, 300, 400);
	BTextView* view = new BTextView(frame, "md", frame, B_FOLLOW_NONE, 0);
	{
		md::MdRenderer renderer(view);
		renderer.SetAutoScroll(false);
		renderer.Write(
			"| K | Beskrivning |\n"
			"|---|---|\n"
			"| a | en ganska lang beskrivning som aldrig skulle rymmas "
			"pa en enda rad i en smal vy |\n"
			"\n");
		renderer.Flush();
	}
	const std::string text = view->Text();
	delete view;

	// The box must fit the rect the view wraps at (the test passed
	// `frame` as the text rect): every table line within that column
	// budget, all identical, and MORE lines than a one-line-per-row
	// table would have (the long cell wrapped).
	BFont mono(be_fixed_font);
	const float glyphW = mono.StringWidth("\xE2\x94\x80");
	const size_t viewCols =
		static_cast<size_t>(frame.Width() / glyphW);
	std::vector<size_t> widths;
	for (const std::string& line : Lines(text))
		if (IsTableLine(line)) widths.push_back(md::DisplayCols(line));
	REQUIRE(widths.size() > 5);           // wrapped: extra physical rows
	for (size_t i = 0; i < widths.size(); ++i) {
		CAPTURE(i);
		CHECK(widths[i] <= viewCols);
		CHECK(widths[i] == widths[0]);
	}
	// Nothing was clipped: the long cell's words all arrived.
	CHECK(text.find("rymmas") != std::string::npos);
	CHECK(text.find("smal") != std::string::npos);
}


TEST_CASE("a rule fits its view on one line, no spill")
{
	// Sized against the text rect with a glyph of slack; the old
	// Bounds-minus-margin guess came out a few glyphs long and every
	// rule soft-wrapped a dribble of dashes onto the next line.
	BRect frame(0, 0, 300, 400);
	BTextView* view = new BTextView(frame, "md", frame, B_FOLLOW_NONE, 0);
	{
		md::MdRenderer renderer(view);
		renderer.SetAutoScroll(false);
		renderer.Write("before\n----------\nafter\n");
		renderer.Flush();
	}
	const std::string text = view->Text();
	delete view;

	BFont mono(be_fixed_font);
	const size_t viewCols = static_cast<size_t>(
		frame.Width() / mono.StringWidth("\xE2\x94\x80"));
	size_t ruleLines = 0;
	for (const std::string& line : Lines(text)) {
		if (line.empty() || line.find_first_not_of(' ') == std::string::npos)
			continue;
		// A line made only of ─ is a rule (or a spilled fragment of one).
		bool allDashes = !line.empty();
		for (size_t i = 0; i + 2 < line.size() && allDashes; i += 3)
			allDashes = line.compare(i, 3, "\xE2\x94\x80") == 0;
		if (!allDashes || line.size() % 3 != 0) continue;
		++ruleLines;
		CHECK(md::DisplayCols(line) <= viewCols);
		CHECK(md::DisplayCols(line) >= 4);
	}
	// Exactly one rule: a spill would show up as a second, short one.
	CHECK(ruleLines == 1);
}


TEST_CASE("rules and tables fit a ZOOMED view (the chat transcript)")
{
	// The markdown demo renders into the chat transcript, which zooms.
	// The rule used to be measured in the unzoomed fixed font and then
	// inserted in the zoomed plain font — two fonts the measurement knew
	// nothing about — so every rule wrapped a dribble of dashes onto the
	// next line. Geometry must hold against the font actually emitted.
	BRect frame(0, 0, 300, 400);
	BTextView* view = new BTextView(frame, "md", frame, B_FOLLOW_NONE, 0);
	const float zoom = 1.4f;
	{
		md::MdRenderer renderer(view);
		renderer.SetAutoScroll(false);
		renderer.SetZoom(zoom);
		renderer.Write(
			"before\n"
			"----------\n"
			"| K | Beskrivning |\n"
			"|---|---|\n"
			"| a | en lang beskrivning som inte ryms pa en rad |\n"
			"\n");
		renderer.Flush();
	}
	const std::string text = view->Text();
	delete view;

	BFont mono(be_fixed_font);
	mono.SetSize(be_fixed_font->Size() * zoom);
	const size_t viewCols = static_cast<size_t>(
		frame.Width() / mono.StringWidth("\xE2\x94\x80"));

	size_t ruleLines = 0;
	std::vector<size_t> tableWidths;
	for (const std::string& line : Lines(text)) {
		bool allDashes = !line.empty() && line.size() % 3 == 0;
		for (size_t i = 0; i + 2 < line.size() && allDashes; i += 3)
			allDashes = line.compare(i, 3, "\xE2\x94\x80") == 0;
		if (allDashes) {
			++ruleLines;
			CHECK(md::DisplayCols(line) <= viewCols);
			continue;
		}
		if (IsTableLine(line)) tableWidths.push_back(md::DisplayCols(line));
	}
	// One rule — a wrap would show as a second, short all-dash line.
	CHECK(ruleLines == 1);
	// And the zoomed table fits the zoomed budget, every line alike.
	REQUIRE(tableWidths.size() >= 4);
	for (size_t i = 0; i < tableWidths.size(); ++i) {
		CAPTURE(i);
		CHECK(tableWidths[i] <= viewCols);
		CHECK(tableWidths[i] == tableWidths[0]);
	}
}


TEST_CASE("separator colons align columns, as the CLI always has")
{
	const std::string text = Render(
		"| L | R | C |\n"
		"|:---|----:|:---:|\n"
		"| a | 1 | x |\n"
		"| bbbb | 1000 | yy |\n"
		"\n");
	// The right-aligned column puts its slack BEFORE the short value:
	// "   1 │" not "1    │". Find the body row holding the lone "1".
	bool sawRightAligned = false;
	for (const std::string& line : Lines(text)) {
		if (line.find("\xE2\x94\x82") == std::string::npos) continue;
		if (line.find(" a ") == std::string::npos) continue;
		// Cell 2 of this row is "   1" (right-aligned in a 4-wide col).
		sawRightAligned = line.find("   1 \xE2\x94\x82") != std::string::npos;
	}
	CHECK(sawRightAligned);
}
