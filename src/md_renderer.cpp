#include "md_renderer.h"

#include "md_text.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>

namespace md {

// ---------------------------------------------------------------------------
// Colour constants (dark theme palette matching gui styling)
// ---------------------------------------------------------------------------
namespace {

const rgb_color kColorText       = { 220, 220, 220, 255 };
const rgb_color kColorDim        = { 140, 140, 140, 255 };
const rgb_color kColorCode       = { 200, 200, 160, 255 }; // warm mono
const rgb_color kColorCodeBg     = {  50,  50,  45, 255 }; // subtle bg
const rgb_color kColorH1         = { 255, 200, 100, 255 }; // golden
const rgb_color kColorH2         = { 180, 220, 255, 255 }; // sky blue
const rgb_color kColorH3         = { 200, 255, 200, 255 }; // soft green
const rgb_color kColorBlockquote = { 150, 150, 150, 255 };
const rgb_color kColorLink       = {  86, 180, 233, 255 }; // same as user label
const rgb_color kColorHRule      = { 100, 100, 100, 255 };

// Table colours.
const rgb_color kColorTableBorder  = {  80, 130, 130, 255 }; // muted teal
const rgb_color kColorTableHeader  = { 255, 255, 255, 255 }; // white bold
const rgb_color kColorTableCell    = { 215, 215, 220, 255 }; // near-white
const rgb_color kColorTableAlt     = { 175, 175, 185, 255 }; // slightly dimmer

} // namespace

// ---------------------------------------------------------------------------
// MdRenderer
// ---------------------------------------------------------------------------

MdRenderer::MdRenderer(BTextView* view)
	: fView(view)
{
}

void MdRenderer::Write(const std::string& chunk)
{
	fLineBuf += chunk;
	size_t pos = 0;
	while (true) {
		const size_t nl = fLineBuf.find('\n', pos);
		if (nl == std::string::npos) {
			// No complete line yet; leave remainder in buffer.
			fLineBuf = fLineBuf.substr(pos);
			return;
		}
		const std::string line = fLineBuf.substr(pos, nl - pos);
		pos = nl + 1;
		RenderLine(line);
	}
}

void MdRenderer::Flush()
{
	// Flush any pending table before the partial line.
	if (fInTable)
		FlushTable();

	if (!fLineBuf.empty()) {
		RenderLine(fLineBuf);
		fLineBuf.clear();
	}
}

// ---------------------------------------------------------------------------
// Table helpers — pure string logic lives in md_text.cpp (unit-tested);
// these thin members forward so the class API stays unchanged.
// ---------------------------------------------------------------------------

bool MdRenderer::IsTableRow(const std::string& line)
{
	return md::IsTableRow(line);
}

bool MdRenderer::IsSeparatorRow(const std::string& line)
{
	return md::IsSeparatorRow(line);
}

std::vector<std::string> MdRenderer::SplitCells(const std::string& line)
{
	return md::SplitCells(line);
}

// Flush the accumulated table rows as a box-drawing table into the BTextView.
void MdRenderer::FlushTable()
{
	if (fTableRows.empty()) {
		fInTable = false;
		fSeparatorRow = -1;
		fTableAligns.clear();
		return;
	}

	// ── 1. Normalise column count ─────────────────────────────────────────
	size_t nCols = 0;
	for (const auto& row : fTableRows)
		nCols = std::max(nCols, row.size());
	if (nCols == 0) {
		fInTable = false;
		fSeparatorRow = -1;
		fTableRows.clear();
		fTableAligns.clear();
		return;
	}
	for (auto& row : fTableRows)
		while (row.size() < nCols) row.push_back("");

	// ── 2. Compute column widths — DISPLAY columns, not bytes ────────────
	// Bytes overpad anything outside ASCII: one Swedish word per cell and
	// every border to its right drifted. Measured on the text the READER
	// sees — inline markers (**, *, backticks) are consumed by rendering,
	// so counting them would overpad every styled cell. See md_text.h.
	std::vector<size_t> colW(nCols, 1);
	for (const auto& row : fTableRows)
		for (size_t c = 0; c < nCols; ++c)
			colW[c] = std::max(colW[c],
			                   md::DisplayCols(md::StripInlineMarkers(row[c])));

	// ── 2b. Fit the table to the view ─────────────────────────────────────
	// A table wider than the view used to hand the problem to BTextView's
	// soft wrap, which folds the box into soup. The columns are fitted to
	// the room instead (md::FitColumns) and overflowing cells WRAP inside
	// their column — a report's content is for reading, so it must never
	// be clipped away. An unattached or zero-width view (the headless
	// tests) imposes no limit.
	{
		BFont mono(be_fixed_font);
		mono.SetSize(be_fixed_font->Size() * fZoom);   // match emission
		const float glyphW = mono.StringWidth("\xE2\x94\x80"); // one ─
		// The rect the view actually wraps at, like AppendHRule — Bounds
		// minus a guessed margin was a few glyphs off, enough for the
		// box's longest lines to soft-wrap anyway.
		float viewW = fView != nullptr ? fView->TextRect().Width() : 0.0f;
		if (viewW <= 0.0f && fView != nullptr)
			viewW = fView->Bounds().Width() - 16.0f;
		if (glyphW > 0.0f && viewW > 0.0f) {
			const size_t viewCols = static_cast<size_t>(viewW / glyphW);
			// Borders and padding cost "│ " + " " per column plus the
			// closing "│"; one more column of slack for float rounding.
			const size_t overhead = nCols * 3 + 2;
			const size_t budget = viewCols > overhead
			    ? viewCols - overhead : nCols * 3;
			colW = md::FitColumns(colW, budget);
		}
	}

	// ── 3. Box-drawing helpers ────────────────────────────────────────────
	// Build a horizontal border line.
	// left/mid/right are UTF-8 encoded single box-drawing characters.
	// fill is the horizontal bar character (─ or ═).
	auto makeBorder = [&](const char* left, const char* mid,
	                      const char* right, const char* fill) -> std::string {
		std::string s = left;
		for (size_t c = 0; c < nCols; ++c) {
			for (size_t k = 0; k < colW[c] + 2; ++k) s += fill;
			s += (c + 1 < nCols) ? mid : right;
		}
		return s + "\n";
	};

	// ── 4. Determine header boundary ─────────────────────────────────────
	// Rows before fSeparatorRow are header rows; if no separator was seen
	// treat the first row as the header.
	size_t headerEnd = (fSeparatorRow > 0)
	    ? static_cast<size_t>(fSeparatorRow)
	    : 1;

	// ── 5. Emit fonts ─────────────────────────────────────────────────────
	// Monospace for the whole table so columns align, at the view's zoom
	// — the budget above measured the zoomed glyph, and emitting at the
	// default size would make the fit arithmetic describe a different
	// table than the one on screen.
	BFont monoPlain(be_fixed_font);
	monoPlain.SetSize(be_fixed_font->Size() * fZoom);

	BFont monoBold(be_fixed_font);
	monoBold.SetSize(be_fixed_font->Size() * fZoom);
	monoBold.SetFace(B_BOLD_FACE);

	BFont monoItalic(be_fixed_font);
	monoItalic.SetSize(be_fixed_font->Size() * fZoom);
	monoItalic.SetFace(B_ITALIC_FACE);

	// Helper: append a string with the given font and colour.
	auto emit = [&](const std::string& text, const BFont& font, rgb_color color) {
		if (text.empty()) return;
		text_run_array* tra = static_cast<text_run_array*>(
			malloc(sizeof(text_run_array) + sizeof(text_run)));
		if (!tra) {
			fView->Insert(text.c_str(), static_cast<int32>(text.size()));
			return;
		}
		tra->count          = 1;
		tra->runs[0].offset = 0;
		tra->runs[0].font   = font;
		tra->runs[0].color  = color;
		const int32 pos = fView->TextLength();
		fView->Insert(pos, text.c_str(), static_cast<int32>(text.size()), tra);
		free(tra);
	};

	// ── 6. Draw the table ─────────────────────────────────────────────────
	// Opening newline for separation from previous content.
	emit("\n", monoPlain, kColorTableCell);

	// Top border:  ┌───────┬───────┐
	//              U+250C  U+252C  U+2510  U+2500
	emit(makeBorder("┌", "┬", "┐", "─"), monoPlain, kColorTableBorder);

	for (size_t r = 0; r < fTableRows.size(); ++r) {
		const auto& row    = fTableRows[r];
		const bool  isHdr  = (r < headerEnd);

		// Row cells, possibly several physical lines: each cell's parsed
		// spans are wrapped to its fitted width (`**bold**` renders bold,
		// `code` in the warm mono colour), and short cells pad with
		// blanks so the borders stay a straight line down every wrapped
		// row.
		std::vector<std::vector<std::vector<md::InlineSpan>>> wrapped(nCols);
		size_t nLines = 1;
		for (size_t c = 0; c < nCols; ++c) {
			wrapped[c] = md::WrapSpans(md::ParseInlineSpans(row[c]),
			                           colW[c]);
			nLines = std::max(nLines, wrapped[c].size());
		}
		const rgb_color cellColor = isHdr ? kColorTableHeader
			: (r % 2 == 0) ? kColorTableCell : kColorTableAlt;
		for (size_t li = 0; li < nLines; ++li) {
			for (size_t c = 0; c < nCols; ++c) {
				emit("│ ", monoPlain, kColorTableBorder);
				// Alignment from the separator row (":--" / "--:" /
				// ":-:"), matching the CLI at last. Headers centre over
				// their column regardless — a header names the column,
				// it does not share its data's justification.
				const md::CellAlign align =
					c < fTableAligns.size() ? fTableAligns[c]
					                        : md::CellAlign::Left;
				size_t content = 0;
				if (li < wrapped[c].size())
					for (const md::InlineSpan& span : wrapped[c][li])
						content += md::DisplayCols(span.text);
				const size_t slack = colW[c] > content
				                   ? colW[c] - content : 0;
				size_t padLeft = 0;
				if (isHdr || align == md::CellAlign::Center)
					padLeft = slack / 2;
				else if (align == md::CellAlign::Right)
					padLeft = slack;
				if (padLeft > 0)
					emit(std::string(padLeft, ' '),
					     monoPlain, cellColor);
				if (li < wrapped[c].size()) {
					for (const md::InlineSpan& span : wrapped[c][li]) {
						const BFont* font = &monoPlain;
						if (isHdr || span.bold) font = &monoBold;
						else if (span.italic)   font = &monoItalic;
						emit(span.text, *font,
						     span.code ? kColorCode : cellColor);
					}
				}
				if (slack > padLeft)
					emit(std::string(slack - padLeft, ' '),
					     monoPlain, cellColor);
				emit(" ", monoPlain, kColorTableBorder);
			}
			emit("│\n", monoPlain, kColorTableBorder);
		}

		// After the last header row: double horizontal separator  ╞═══╪═══╡
		//                                               U+255E  U+256A  U+2561  U+2550
		if (isHdr && r + 1 == headerEnd)
			emit(makeBorder("╞", "╪", "╡", "═"), monoPlain, kColorTableBorder);
		// Between body rows: light separator  ├───┼───┤
		//                             U+251C  U+253C  U+2524
		else if (!isHdr && r + 1 < fTableRows.size())
			emit(makeBorder("├", "┼", "┤", "─"), monoPlain, kColorTableBorder);
	}

	// Bottom border:  └───────┴───────┘
	//                 U+2514  U+2534  U+2518
	emit(makeBorder("└", "┴", "┘", "─"), monoPlain, kColorTableBorder);
	emit("\n", monoPlain, kColorTableCell);

	// Scroll so the bottom of the table is visible.
	ScrollToEnd();

	// ── 7. Reset state ────────────────────────────────────────────────────
	fInTable = false;
	fSeparatorRow = -1;
	fTableRows.clear();
	fTableAligns.clear();
}

// ---------------------------------------------------------------------------
// AppendRun — emit a styled text run to BTextView
// ---------------------------------------------------------------------------

void MdRenderer::AppendRun(const Run& r)
{
	if (r.text.empty()) return;

	// Build font.
	BFont font(r.monospace ? be_fixed_font : be_plain_font);
	// Apply the heading/body relative scale and the user's zoom factor so
	// new text renders at the chosen size immediately.
	const float sizeMul = r.sizeScale * fZoom;
	if (sizeMul != 1.0f) {
		font.SetSize(font.Size() * sizeMul);
	}
	uint16 face = B_REGULAR_FACE;
	if (r.bold)   face |= B_BOLD_FACE;
	if (r.italic) face |= B_ITALIC_FACE;
	if (r.underline) face |= B_UNDERSCORE_FACE;
	if (face != B_REGULAR_FACE) font.SetFace(face);

	// Build colour.
	rgb_color color = kColorText;
	if (r.hasColor) color = r.color;
	else if (r.monospace) color = kColorCode;

	text_run_array* tra = static_cast<text_run_array*>(
		malloc(sizeof(text_run_array) + sizeof(text_run)));
	if (!tra) {
		fView->Insert(r.text.c_str(), static_cast<int32>(r.text.size()));
		return;
	}
	tra->count       = 1;
	tra->runs[0].offset = 0;
	tra->runs[0].font   = font;
	tra->runs[0].color  = color;

	const int32 start = fView->TextLength();
	fView->Insert(start, r.text.c_str(), static_cast<int32>(r.text.size()), tra);
	free(tra);

	// Optional code background via view colour behind the text.
	// BTextView doesn't support per-run background. We skip it for now;
	// the warm foreground colour is enough to distinguish inline code.
}

void MdRenderer::ScrollToEnd()
{
	if (!fAutoScroll) return;
	fView->ScrollToOffset(fView->TextLength());
}

// ---------------------------------------------------------------------------
// AppendHRule
// ---------------------------------------------------------------------------

void MdRenderer::AppendHRule()
{
	// A row of U+2500 BOX DRAWINGS LIGHT HORIZONTAL characters.
	//
	// Measured with EXACTLY the font the run is inserted in: the fixed
	// font at the current zoom, with `monospace` set on the run so
	// AppendRun picks the same face. This used to measure the unzoomed
	// fixed font and then insert in the zoomed PLAIN font — two fonts
	// the measurement knew nothing about — so in the chat transcript
	// (which zooms; the reports pane does not) every rule came out long
	// and soft-wrapped a dribble of dashes onto the next line.
	//
	// Width is the TEXT RECT, not Bounds(): that is where BTextView
	// wraps. One glyph of slack covers the float rounding between
	// n×StringWidth and the view's own line measurer.
	BFont mono(be_fixed_font);
	mono.SetSize(be_fixed_font->Size() * fZoom);
	const float glyphW = mono.StringWidth("\xE2\x94\x80"); // width of one ─
	float textW = fView != nullptr ? fView->TextRect().Width() : 0.0f;
	if (textW <= 0.0f && fView != nullptr)
		textW = fView->Bounds().Width() - 16.0f;
	const int nchars = (glyphW > 0.0f && textW > 0.0f)
	    ? std::max(4, static_cast<int>(textW / glyphW) - 2)
	    : 40; // safe fallback; -2: one glyph for float rounding, one so a
	          // small later window shrink does not wrap every old rule
	std::string rule;
	rule.reserve(static_cast<size_t>(nchars) * 3 + 1);
	for (int i = 0; i < nchars; ++i) rule += "\xE2\x94\x80"; // U+2500 ─
	rule += '\n';

	Run r;
	r.text      = rule;
	r.monospace = true;
	r.hasColor  = true;
	r.color     = kColorHRule;
	AppendRun(r);
}

// ---------------------------------------------------------------------------
// RenderInline — handle **bold**, *italic*, `code`, [link](url) within a line
// ---------------------------------------------------------------------------

void MdRenderer::RenderInline(const std::string& text, const Run& base)
{
	// Simple state-machine parser. We scan left to right; when we find
	// a marker we emit the text before it and toggle the corresponding
	// state. Nested markers are not supported (matches most Markdown).

	size_t i = 0;
	const size_t n = text.size();

	// Accumulated plain-text span since the last marker.
	std::string plain;

	auto flush_plain = [&]() {
		if (plain.empty()) return;
		Run r = base;
		r.text = plain;
		AppendRun(r);
		plain.clear();
	};

	while (i < n) {
		// ── Inline code: `...` ─────────────────────────────────────────
		if (text[i] == '`') {
			const size_t end = text.find('`', i + 1);
			if (end != std::string::npos) {
				flush_plain();
				Run r = base;
				r.text      = text.substr(i + 1, end - i - 1);
				r.monospace = true;
				r.hasColor  = true;
				r.color     = kColorCode;
				AppendRun(r);
				i = end + 1;
				continue;
			}
		}

		// ── Bold: **...** or __...__ ───────────────────────────────────
		if (i + 1 < n &&
		    ((text[i] == '*' && text[i+1] == '*') ||
		     (text[i] == '_' && text[i+1] == '_'))) {
			const char delim = text[i];
			const size_t end = text.find(std::string(2, delim), i + 2);
			if (end != std::string::npos) {
				flush_plain();
				Run r = base;
				r.text = text.substr(i + 2, end - i - 2);
				r.bold = true;
				AppendRun(r);
				i = end + 2;
				continue;
			}
		}

		// ── Italic: *...* or _..._ (single) ───────────────────────────
		if ((text[i] == '*' || text[i] == '_') &&
		    (i == 0 || text[i-1] != text[i])) {
			const char delim = text[i];
			const size_t end = text.find(delim, i + 1);
			if (end != std::string::npos &&
			    (end + 1 >= n || text[end + 1] != delim)) {
				flush_plain();
				Run r = base;
				r.text   = text.substr(i + 1, end - i - 1);
				r.italic = true;
				AppendRun(r);
				i = end + 1;
				continue;
			}
		}

		// ── Link: [text](url) ──────────────────────────────────────────
		if (text[i] == '[') {
			const size_t close = text.find(']', i + 1);
			if (close != std::string::npos && close + 1 < n &&
			    text[close + 1] == '(') {
				const size_t urlEnd = text.find(')', close + 2);
				if (urlEnd != std::string::npos) {
					flush_plain();
					const std::string linkText = text.substr(i + 1, close - i - 1);
					const std::string url      = text.substr(close + 2, urlEnd - close - 2);
					fUrls.push_back(url);

					Run r = base;
					r.text      = linkText;
					r.hasColor  = true;
					r.color     = kColorLink;
					r.underline = true;
					AppendRun(r);
					i = urlEnd + 1;
					continue;
				}
			}
		}

		plain += text[i++];
	}
	flush_plain();
}

// ---------------------------------------------------------------------------
// RenderLine — determine line type, then call RenderInline for inline spans
// ---------------------------------------------------------------------------

void MdRenderer::RenderLine(const std::string& rawLine)
{
	// Strip trailing CR if present.
	std::string line = rawLine;
	if (!line.empty() && line.back() == '\r') line.pop_back();

	// ── Table accumulation ─────────────────────────────────────────────────
	// Buffer table rows until a non-table line arrives, then flush the
	// complete table so column widths can be computed before any output.
	if (IsTableRow(line)) {
		fInTable = true;
		fLastWasBlank = false;
		if (IsSeparatorRow(line)) {
			// Record where the header/body split is, but don't store
			// cells — and keep the alignment the colons spell.
			if (fSeparatorRow < 0) {
				fSeparatorRow = static_cast<int>(fTableRows.size());
				fTableAligns  = md::SeparatorAligns(line);
			}
		} else {
			fTableRows.push_back(SplitCells(line));
		}
		return; // accumulate; don't render yet
	}

	// Non-table line: flush any accumulated table first.
	if (fInTable)
		FlushTable();

	// ── Blank line: paragraph break ────────────────────────────────────────
	if (line.empty()) {
		if (!fLastWasBlank) {
			Run r;
			r.text = "\n";
			AppendRun(r);
		}
		fLastWasBlank = true;
		ScrollToEnd();
		return;
	}
	fLastWasBlank = false;

	// ── Horizontal rule ───────────────────────────────────────────────────
	// The shared CommonMark test, because the literal comparisons this
	// used to make ("---", "***", "___" and two spaced spellings, exactly)
	// missed what models actually emit: "----------" and friends fell
	// through and rendered as a line of literal dashes.
	if (md::IsThematicBreak(line)) {
		AppendHRule();
		ScrollToEnd();
		return;
	}

	// ── Headings: ### before ## before # to avoid prefix ambiguity ────────
	if (!line.empty() && line[0] == '#') {
		size_t level = 0;
		while (level < line.size() && line[level] == '#') ++level;
		// Require a space after the hashes.
		if (level < line.size() && line[level] == ' ') {
			const std::string content = line.substr(level + 1);
			Run base;
			base.bold = true;
			switch (level) {
				case 1:
					base.sizeScale = 1.6f;
					base.hasColor  = true;
					base.color     = kColorH1;
					break;
				case 2:
					base.sizeScale = 1.35f;
					base.hasColor  = true;
					base.color     = kColorH2;
					break;
				default:
					base.sizeScale = 1.15f;
					base.hasColor  = true;
					base.color     = kColorH3;
					break;
			}
			// Leading newline for visual separation.
			{
				Run nl;
				nl.text = "\n";
				AppendRun(nl);
			}
			// Pass through RenderInline so **bold** inside headings works.
			RenderInline(content, base);
			{
				Run nl;
				nl.text = "\n";
				AppendRun(nl);
			}
			ScrollToEnd();
			return;
		}
	}

	// ── Blockquote: > ... ─────────────────────────────────────────────────
	if (!line.empty() && line[0] == '>') {
		const std::string content = (line.size() > 1 && line[1] == ' ')
		    ? line.substr(2) : line.substr(1);
		// Indent marker.
		{
			Run r;
			r.text     = "  \xE2\x94\x82 "; // U+2502 │
			r.hasColor = true;
			r.color    = kColorBlockquote;
			AppendRun(r);
		}
		Run base;
		base.italic    = true;
		base.hasColor  = true;
		base.color     = kColorBlockquote;
		RenderInline(content, base);
		Run nl; nl.text = "\n"; AppendRun(nl);
		ScrollToEnd();
		return;
	}

	// ── Unordered list: - / * / + ─────────────────────────────────────────
	if (line.size() >= 2 &&
	    (line[0] == '-' || line[0] == '*' || line[0] == '+') &&
	    line[1] == ' ') {
		const std::string content = line.substr(2);
		{
			Run r;
			r.text     = "  \xE2\x80\xA2 "; // U+2022 •
			r.hasColor = true;
			r.color    = kColorDim;
			AppendRun(r);
		}
		Run base;
		RenderInline(content, base);
		Run nl; nl.text = "\n"; AppendRun(nl);
		ScrollToEnd();
		return;
	}

	// ── Indented unordered list (2–4 spaces then - / * / +) ───────────────
	{
		size_t indent = 0;
		while (indent < line.size() && line[indent] == ' ') ++indent;
		if (indent >= 2 && indent + 1 < line.size() &&
		    (line[indent] == '-' || line[indent] == '*' || line[indent] == '+') &&
		    line[indent + 1] == ' ') {
			const std::string content = line.substr(indent + 2);
			{
				Run r;
				// Extra indent for nested bullets.
				r.text     = std::string(indent + 2, ' ') + "\xE2\x80\xA2 ";
				r.hasColor = true;
				r.color    = kColorDim;
				AppendRun(r);
			}
			Run base;
			RenderInline(content, base);
			Run nl; nl.text = "\n"; AppendRun(nl);
			ScrollToEnd();
			return;
		}
	}

	// ── Ordered list: 1. / 2. / ... ───────────────────────────────────────
	{
		size_t j = 0;
		while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j]))) ++j;
		if (j > 0 && j < line.size() && line[j] == '.' &&
		    j + 1 < line.size() && line[j + 1] == ' ') {
			const std::string number  = line.substr(0, j + 1) + " ";
			const std::string content = line.substr(j + 2);
			{
				Run r;
				r.text     = "  " + number;
				r.hasColor = true;
				r.color    = kColorDim;
				AppendRun(r);
			}
			Run base;
			RenderInline(content, base);
			Run nl; nl.text = "\n"; AppendRun(nl);
			ScrollToEnd();
			return;
		}
	}

	// ── Plain paragraph line ───────────────────────────────────────────────
	Run base;
	RenderInline(line, base);
	Run nl; nl.text = "\n"; AppendRun(nl);
	ScrollToEnd();
}

// ---------------------------------------------------------------------------
// StripHtml — moved to md_text.cpp (pure logic, unit-tested). Callers still
// reach it via md::StripHtml declared in md_text.h.
// ---------------------------------------------------------------------------

} // namespace md
