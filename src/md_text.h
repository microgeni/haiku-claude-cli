#ifndef HAIKU_CLAUDE_CLI_MD_TEXT_H
#define HAIKU_CLAUDE_CLI_MD_TEXT_H

#include <string>
#include <vector>

// md_text — pure string transforms shared by the markdown renderers.
//
// These functions have no BeAPI / BTextView dependency, so they compile
// and link on every target (Haiku, macOS/nix) and are exercised directly
// by the unit tests in tests/unit/. MdRenderer (GUI) forwards to them so
// the table-parsing and HTML-stripping logic lives in exactly one place.

namespace md {

// Returns true if `line` looks like a markdown table row: it contains at
// least one '|' and, when trimmed, either starts with '|' or has an
// embedded " | ".
bool IsTableRow(const std::string& line);

// Returns true if `line` is a table separator row (|---|:--:|---|): it
// contains only '|', '-', ':', and whitespace, with at least one '-'.
bool IsSeparatorRow(const std::string& line);

// Column alignment, as a separator row's colons spell it: ":--" left,
// "--:" right, ":-:" centre, bare dashes left. One entry per cell of
// `line`. The CLI has honoured these from the start; the GUI renderer
// consumes them too now, so the same markdown aligns the same way in
// both front ends.
enum class CellAlign { Left, Right, Center };
std::vector<CellAlign> SeparatorAligns(const std::string& line);

// Split a pipe-delimited table row into trimmed cell strings, stripping
// the outer '|' characters first.
std::vector<std::string> SplitCells(const std::string& line);

// Strip HTML tags and decode common entities from a string, inserting
// newlines before block-level tags. Used to make WebFetch output readable.
std::string StripHtml(const std::string& html);

// ── Unicode-aware measurement ────────────────────────────────────────────
// Table columns are padded with spaces in a fixed-width font, so every
// width in the table math must be DISPLAY COLUMNS, never bytes and never
// codepoints. Bytes overpad anything outside ASCII ("å" is two bytes, one
// column — a Swedish word per cell and every border drifts right);
// codepoints get East Asian text and emoji wrong (one codepoint, two
// columns) and combining marks wrong (one codepoint, zero columns).

// Display columns of UTF-8 text: combining marks and zero-width
// characters count 0, East Asian wide characters and emoji count 2,
// everything else 1. Malformed bytes count 1 rather than derailing.
size_t DisplayCols(const std::string& utf8);

// The longest prefix of `utf8` that fits `maxCols` display columns.
// Cuts only on character boundaries, so it can never manufacture an
// invalid UTF-8 sequence the way byte-wise substr() could; a wide
// character that would straddle the limit is dropped whole.
std::string ClipCols(const std::string& utf8, size_t maxCols);

// A CommonMark thematic break: three or more of the same '-', '*' or '_',
// optionally separated by spaces, after at most three columns of indent,
// with nothing else on the line. "---", "----------" and "- - -" all
// qualify; "|---|" (a table separator) and "--" do not. Both renderers
// use this so a rule means the same thing in the CLI and the GUI.
bool IsThematicBreak(const std::string& line);

// ── Inline spans ─────────────────────────────────────────────────────────
// A table cell's text split at its inline markers, so `**bold**` can be
// RENDERED bold instead of wearing its asterisks — and so the markers
// never count toward the column width (they occupy no columns once
// rendered, and counting them overpads the column for every styled cell).
//
// Deliberately handles only what table cells actually carry: `code`
// (verbatim inside, nothing nested), **bold** and *italic*. Underscore
// emphasis is NOT parsed — `file_name` and `claude:last_run` are everyday
// cell content, and mangling identifiers is worse than showing a rare
// `__bold__` literally. An unclosed marker is literal text, never a
// style that silently runs to the end of the cell.
struct InlineSpan {
	std::string text;
	bool bold   = false;
	bool italic = false;
	bool code   = false;
};
std::vector<InlineSpan> ParseInlineSpans(const std::string& text);

// The text a reader sees once markers are consumed — the concatenation
// of ParseInlineSpans' texts. This is what table width math measures.
std::string StripInlineMarkers(const std::string& text);

// ── Fitting a table into the room it has ─────────────────────────────────
// A table is drawn at its natural column widths only when they fit; past
// that, the wide columns give way and their cells wrap. Clipping instead
// would eat report content, and leaving the table wide hands the problem
// to the terminal's hard wrap, which shreds the box into soup.

// Shrink `natural` column widths to fit `available` columns in total.
// Columns at or under their fair share keep their width; the remainder
// is divided among the wide ones, never below `minCol`. If even
// minimums do not fit, every column gets `minCol` and the table is as
// narrow as it honestly can be. Natural widths that already fit come
// back unchanged.
std::vector<size_t> FitColumns(const std::vector<size_t>& natural,
                               size_t available, size_t minCol = 3);

// Word-wrap styled spans into lines of at most `width` display columns.
// Wrapping prefers spaces; a single word wider than the line is split on
// character boundaries (ClipCols) rather than overflowing. Styles ride
// with their words. Always returns at least one (possibly empty) line.
std::vector<std::vector<InlineSpan>>
WrapSpans(const std::vector<InlineSpan>& spans, size_t width);

} // namespace md

#endif // HAIKU_CLAUDE_CLI_MD_TEXT_H
