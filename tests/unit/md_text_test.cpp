// Unit tests for md::md_text — the pure string transforms shared by the
// markdown renderers. No BeAPI dependency, so this links and runs on every
// target (Haiku, macOS/nix, CI).
//
// Build: see the `test-unit` target in the top-level Makefile.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/md_text.h"

using md::IsTableRow;
using md::IsSeparatorRow;
using md::SplitCells;
using md::StripHtml;

// ── IsTableRow ──────────────────────────────────────────────────────────────

TEST_CASE("IsTableRow: leading pipe is a table row") {
	CHECK(IsTableRow("| a | b |"));
	CHECK(IsTableRow("  | a | b |"));   // leading whitespace tolerated
	CHECK(IsTableRow("\t| a |"));       // leading tab
}

TEST_CASE("IsTableRow: embedded ' | ' counts even without a leading pipe") {
	CHECK(IsTableRow("a | b"));
	CHECK(IsTableRow("col1 | col2 | col3"));
}

TEST_CASE("IsTableRow: no pipe is not a table row") {
	CHECK_FALSE(IsTableRow("just a sentence"));
	CHECK_FALSE(IsTableRow(""));
}

TEST_CASE("IsTableRow: a bare pipe with no spacing and no leading pipe is rejected") {
	// "a|b" has a pipe but no leading '|' and no ' | ' — current behaviour
	// treats this as NOT a table row. This pins the documented contract.
	CHECK_FALSE(IsTableRow("a|b"));
}

// ── IsSeparatorRow ──────────────────────────────────────────────────────────

TEST_CASE("IsSeparatorRow: classic separators") {
	CHECK(IsSeparatorRow("|---|---|"));
	CHECK(IsSeparatorRow("| --- | --- |"));
	CHECK(IsSeparatorRow("---"));
}

TEST_CASE("IsSeparatorRow: alignment markers are allowed") {
	CHECK(IsSeparatorRow("|:---|---:|:--:|"));
	CHECK(IsSeparatorRow(":---: | :---:"));
}

TEST_CASE("IsSeparatorRow: must contain at least one dash") {
	CHECK_FALSE(IsSeparatorRow("|   |   |"));  // pipes/space only, no dash
	CHECK_FALSE(IsSeparatorRow(""));
	CHECK_FALSE(IsSeparatorRow("::::"));
}

TEST_CASE("IsSeparatorRow: any other glyph disqualifies") {
	CHECK_FALSE(IsSeparatorRow("| a- |"));      // letter present
	CHECK_FALSE(IsSeparatorRow("|--- x ---|")); // stray letter
}

// ── SplitCells ──────────────────────────────────────────────────────────────

TEST_CASE("SplitCells: strips outer pipes and trims each cell") {
	auto cells = SplitCells("| a | b | c |");
	REQUIRE(cells.size() == 3);
	CHECK(cells[0] == "a");
	CHECK(cells[1] == "b");
	CHECK(cells[2] == "c");
}

TEST_CASE("SplitCells: works without outer pipes") {
	auto cells = SplitCells("a | b");
	REQUIRE(cells.size() == 2);
	CHECK(cells[0] == "a");
	CHECK(cells[1] == "b");
}

TEST_CASE("SplitCells: preserves empty interior cells") {
	auto cells = SplitCells("| a |  | c |");
	REQUIRE(cells.size() == 3);
	CHECK(cells[0] == "a");
	CHECK(cells[1] == "");
	CHECK(cells[2] == "c");
}

TEST_CASE("SplitCells: trims surrounding whitespace on the whole row") {
	auto cells = SplitCells("   |  x  |  y  |   ");
	REQUIRE(cells.size() == 2);
	CHECK(cells[0] == "x");
	CHECK(cells[1] == "y");
}

// ── StripHtml ───────────────────────────────────────────────────────────────

TEST_CASE("StripHtml: removes tags, keeps text") {
	CHECK(StripHtml("<b>hello</b>") == "hello");
	CHECK(StripHtml("<span class=\"x\">hi</span>") == "hi");
}

TEST_CASE("StripHtml: decodes named entities") {
	CHECK(StripHtml("a &amp; b") == "a & b");
	CHECK(StripHtml("&lt;tag&gt;") == "<tag>");
	CHECK(StripHtml("&quot;q&quot; &apos;a&apos;") == "\"q\" 'a'");
	CHECK(StripHtml("a&nbsp;b") == "a b");
}

TEST_CASE("StripHtml: decodes numeric entities (decimal and hex)") {
	CHECK(StripHtml("&#65;&#66;&#67;") == "ABC");   // decimal
	CHECK(StripHtml("&#x41;&#x42;") == "AB");        // hex
}

TEST_CASE("StripHtml: out-of-range numeric entities become '?'") {
	// Code points >= 128 are not emitted as raw bytes; they map to '?'.
	CHECK(StripHtml("&#256;") == "?");
}

TEST_CASE("StripHtml: unknown entity passes through verbatim") {
	CHECK(StripHtml("100&percnt; done") == "100&percnt; done");
}

TEST_CASE("StripHtml: block tags insert a newline before content") {
	CHECK(StripHtml("one<p>two") == "one\ntwo");
	CHECK(StripHtml("a<br>b") == "a\nb");
	CHECK(StripHtml("<li>x<li>y") == "x\ny");
}

TEST_CASE("StripHtml: collapses 3+ consecutive newlines to at most 2") {
	CHECK(StripHtml("a\n\n\n\n\nb") == "a\n\nb");
}

TEST_CASE("StripHtml: empty input yields empty output") {
	CHECK(StripHtml("") == "");
}


// ── Unicode-aware table measurement ─────────────────────────────────────
//
// The failure these guard: table column widths computed in BYTES padded
// "å" (two bytes, one column) one space too wide, so any Swedish word in
// a cell pushed every border to its right out of line — and byte-wise
// truncation could slice a UTF-8 sequence in half. Widths must be display
// columns: wide CJK/emoji = 2, combining marks = 0, everything else 1.

TEST_CASE("display columns, not bytes and not codepoints")
{
	CHECK(md::DisplayCols("") == 0);
	CHECK(md::DisplayCols("abc") == 3);
	CHECK(md::DisplayCols("\xC3\xA5\xC3\xA4\xC3\xB6") == 3);        // åäö
	CHECK(md::DisplayCols("\xE2\x86\x92") == 1);                    // →
	CHECK(md::DisplayCols("\xE2\x94\x80") == 1);                    // ─
	CHECK(md::DisplayCols("\xE6\x97\xA5\xE6\x9C\xAC") == 4);        // 日本
	CHECK(md::DisplayCols("\xF0\x9F\x8E\x89") == 2);                // 🎉
	// e + combining acute: one column, not two.
	CHECK(md::DisplayCols("e\xCC\x81") == 1);
	// Mixed: "på 日本" = 2 + 1 + 4.
	CHECK(md::DisplayCols("p\xC3\xA5 \xE6\x97\xA5\xE6\x9C\xAC") == 7);
	// A malformed lead byte costs one column, not an infinite loop.
	CHECK(md::DisplayCols("a\xFFz") == 3);
	// A truncated sequence at the end: one column per stray byte.
	CHECK(md::DisplayCols("a\xE2\x86") == 3);
}

TEST_CASE("clipping cuts on character boundaries only")
{
	// "åäö" to 2 columns = "åä" — four BYTES, and still valid UTF-8.
	CHECK(md::ClipCols("\xC3\xA5\xC3\xA4\xC3\xB6", 2)
	      == "\xC3\xA5\xC3\xA4");
	// A wide character that would straddle the limit is dropped whole:
	// "日本" to 3 columns is just "日" (2 cols), never half of 本.
	CHECK(md::ClipCols("\xE6\x97\xA5\xE6\x9C\xAC", 3) == "\xE6\x97\xA5");
	CHECK(md::ClipCols("abcdef", 4) == "abcd");
	CHECK(md::ClipCols("abc", 10) == "abc");
	CHECK(md::ClipCols("abc", 0).empty());
}

// ── Thematic breaks ─────────────────────────────────────────────────────
//
// The GUI used to match five literal spellings ("---", "***", "___",
// "- - -", "* * *") and nothing else, so the "----------" models love
// rendered as a line of literal dashes.

TEST_CASE("thematic breaks: what qualifies")
{
	CHECK(md::IsThematicBreak("---"));
	CHECK(md::IsThematicBreak("----------"));
	CHECK(md::IsThematicBreak("***"));
	CHECK(md::IsThematicBreak("*****"));
	CHECK(md::IsThematicBreak("___"));
	CHECK(md::IsThematicBreak("- - -"));
	CHECK(md::IsThematicBreak("* * *"));
	CHECK(md::IsThematicBreak("  ---"));          // up to 3 spaces indent
	CHECK(md::IsThematicBreak("---  "));          // trailing spaces
}

TEST_CASE("thematic breaks: what does not")
{
	CHECK_FALSE(md::IsThematicBreak(""));
	CHECK_FALSE(md::IsThematicBreak("--"));       // two is not a rule
	CHECK_FALSE(md::IsThematicBreak("- -"));
	CHECK_FALSE(md::IsThematicBreak("|---|---|")); // a table separator
	CHECK_FALSE(md::IsThematicBreak("--- x"));
	CHECK_FALSE(md::IsThematicBreak("-*-"));      // mixed markers
	CHECK_FALSE(md::IsThematicBreak("- item"));   // a bullet
	CHECK_FALSE(md::IsThematicBreak("text"));
}


// ── Inline spans in table cells ─────────────────────────────────────────
//
// `**bold**` in a cell must render bold, not wear its asterisks — and
// the markers must not count toward the column width. Underscores are
// deliberately NOT emphasis here: file_name and claude:last_run are
// everyday cell content.

TEST_CASE("inline spans: bold, italic, code")
{
	auto spans = md::ParseInlineSpans("a **b** *c* `d`");
	REQUIRE(spans.size() == 6);
	CHECK(spans[0].text == "a ");
	CHECK_FALSE(spans[0].bold);
	CHECK(spans[1].text == "b");
	CHECK(spans[1].bold);
	CHECK(spans[2].text == " ");
	CHECK_FALSE(spans[2].bold);
	CHECK(spans[3].text == "c");
	CHECK(spans[3].italic);
	CHECK_FALSE(spans[3].bold);
	CHECK(spans[4].text == " ");
	CHECK(spans[5].text == "d");
	CHECK(spans[5].code);

	CHECK(md::StripInlineMarkers("a **b** *c* `d`") == "a b c d");
}

TEST_CASE("inline spans: what stays literal")
{
	// Unclosed markers are text, never a style that runs away.
	CHECK(md::StripInlineMarkers("3 * 4") == "3 * 4");
	CHECK(md::StripInlineMarkers("un`closed") == "un`closed");
	// Underscores are identifiers, not emphasis.
	CHECK(md::StripInlineMarkers("file_name_here") == "file_name_here");
	CHECK(md::StripInlineMarkers("__dunder__") == "__dunder__");
	// Code wins over emphasis: asterisks inside backticks are verbatim.
	auto spans = md::ParseInlineSpans("`a * b`");
	REQUIRE(spans.size() == 1);
	CHECK(spans[0].code);
	CHECK(spans[0].text == "a * b");
	// Plain text is one plain span.
	spans = md::ParseInlineSpans("plain");
	REQUIRE(spans.size() == 1);
	CHECK_FALSE(spans[0].bold);
	CHECK_FALSE(spans[0].code);
}

TEST_CASE("inline spans: width is measured on what the reader sees")
{
	CHECK(md::DisplayCols(md::StripInlineMarkers("**fet**")) == 3);
	CHECK(md::DisplayCols(
		md::StripInlineMarkers("**\xC3\xA5\xC3\xA4\xC3\xB6**")) == 3);
}


// ── Fitting and wrapping — wide tables ──────────────────────────────────

TEST_CASE("FitColumns: natural widths that fit come back unchanged")
{
	const std::vector<size_t> natural = { 4, 10, 6 };
	CHECK(md::FitColumns(natural, 30) == natural);
	CHECK(md::FitColumns(natural, 20) == natural);
}

TEST_CASE("FitColumns: wide columns give way, narrow ones keep their width")
{
	// 4 + 40 + 6 = 50 into 30: the narrow columns are untouched and the
	// wide one takes what is left.
	const auto w = md::FitColumns({ 4, 40, 6 }, 30);
	REQUIRE(w.size() == 3);
	CHECK(w[0] == 4);
	CHECK(w[2] == 6);
	CHECK(w[1] == 20);
	CHECK(w[0] + w[1] + w[2] == 30);
}

TEST_CASE("FitColumns: two wide columns share the room")
{
	const auto w = md::FitColumns({ 30, 30, 4 }, 24);
	REQUIRE(w.size() == 3);
	CHECK(w[2] == 4);
	CHECK(w[0] + w[1] == 20);
	CHECK(w[0] >= 9);  // split evenly, give or take the spare column
	CHECK(w[1] >= 9);
}

TEST_CASE("FitColumns: the floor holds even when nothing fits")
{
	for (size_t w : md::FitColumns({ 50, 50, 50 }, 5))
		CHECK(w >= 3);
}

TEST_CASE("WrapSpans: words wrap, styles ride along")
{
	md::InlineSpan bold;
	bold.bold = true;
	bold.text = "ett tv\xC3\xA5 tre fyra";
	const auto lines = md::WrapSpans({ bold }, 8);
	REQUIRE(lines.size() >= 2);
	for (const auto& line : lines) {
		size_t cols = 0;
		for (const auto& s : line) {
			CHECK(s.bold);
			cols += md::DisplayCols(s.text);
		}
		CHECK(cols <= 8);
	}
}

TEST_CASE("WrapSpans: a word wider than the line splits cleanly")
{
	md::InlineSpan span;
	span.text = "abcdefghij";
	const auto lines = md::WrapSpans({ span }, 4);
	REQUIRE(lines.size() == 3);
	CHECK(lines[0][0].text == "abcd");
	CHECK(lines[1][0].text == "efgh");
	CHECK(lines[2][0].text == "ij");
	// And a wide character never splits in half.
	md::InlineSpan cjk;
	cjk.text = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";   // 日本語, 6 cols
	const auto jl = md::WrapSpans({ cjk }, 4);
	for (const auto& line : jl)
		for (const auto& s : line)
			CHECK(md::DisplayCols(s.text) % 2 == 0);
}

TEST_CASE("WrapSpans: empty input is one empty line")
{
	CHECK(md::WrapSpans({}, 10).size() == 1);
}
