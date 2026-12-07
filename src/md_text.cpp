#include "md_text.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace md {

// A line is a table row if it contains at least one '|' and, when trimmed,
// starts with '|' or has an embedded " | ".
bool IsTableRow(const std::string& line)
{
	if (line.find('|') == std::string::npos) return false;
	// Trim leading whitespace.
	size_t start = 0;
	while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
		++start;
	if (start < line.size() && line[start] == '|') return true;
	// Has an embedded " | ".
	return line.find(" | ") != std::string::npos;
}

// A separator row contains only '|', '-', ':', and whitespace, with at
// least one '-'.
bool IsSeparatorRow(const std::string& line)
{
	bool hasDash = false;
	for (char c : line) {
		if (c == '-') { hasDash = true; continue; }
		if (c == '|' || c == ':' || c == ' ' || c == '\t') continue;
		return false;
	}
	return hasDash;
}

std::vector<CellAlign> SeparatorAligns(const std::string& line)
{
	std::vector<CellAlign> out;
	for (const std::string& cell : SplitCells(line)) {
		const bool lead  = !cell.empty() && cell.front() == ':';
		const bool trail = !cell.empty() && cell.back()  == ':';
		if (lead && trail)      out.push_back(CellAlign::Center);
		else if (trail)         out.push_back(CellAlign::Right);
		else                    out.push_back(CellAlign::Left);
	}
	return out;
}


// Split a pipe-delimited row into trimmed cell strings, stripping leading
// and trailing '|' characters first.
std::vector<std::string> SplitCells(const std::string& line)
{
	// Trim leading/trailing whitespace then strip outer '|' chars.
	size_t a = 0;
	while (a < line.size() && (line[a] == ' ' || line[a] == '\t')) ++a;
	size_t b = line.size();
	while (b > a && (line[b-1] == ' ' || line[b-1] == '\t')) --b;
	std::string t = line.substr(a, b - a);
	if (!t.empty() && t.front() == '|') t = t.substr(1);
	if (!t.empty() && t.back()  == '|') t.pop_back();

	std::vector<std::string> cells;
	std::istringstream ss(t);
	std::string cell;
	while (std::getline(ss, cell, '|')) {
		// Trim each cell.
		size_t ca = cell.find_first_not_of(" \t");
		size_t cb = cell.find_last_not_of(" \t");
		cells.push_back((ca == std::string::npos) ? "" : cell.substr(ca, cb - ca + 1));
	}
	return cells;
}

// Strip HTML tags and decode common entities from a string.
std::string StripHtml(const std::string& html)
{
	std::string out;
	out.reserve(html.size());
	bool inTag = false;
	size_t i   = 0;

	while (i < html.size()) {
		if (html[i] == '<') {
			inTag = true;
			// Insert newline before block-level tags for readability.
			const std::string rest = html.substr(i + 1, 10);
			auto startsWithI = [&](const char* tag) -> bool {
				size_t tl = strlen(tag);
				if (rest.size() < tl) return false;
				for (size_t k = 0; k < tl; ++k)
					if (std::tolower(static_cast<unsigned char>(rest[k])) !=
					    std::tolower(static_cast<unsigned char>(tag[k]))) return false;
				return true;
			};
			if (startsWithI("p") || startsWithI("div") ||
			    startsWithI("br") || startsWithI("h1") ||
			    startsWithI("h2") || startsWithI("h3") ||
			    startsWithI("li") || startsWithI("tr")) {
				if (!out.empty() && out.back() != '\n') out += '\n';
			}
			++i;
			continue;
		}
		if (inTag) {
			if (html[i] == '>') inTag = false;
			++i;
			continue;
		}
		// HTML entities.
		if (html[i] == '&') {
			const size_t semi = html.find(';', i + 1);
			if (semi != std::string::npos && semi - i <= 10) {
				const std::string ent = html.substr(i + 1, semi - i - 1);
				if      (ent == "amp")  out += '&';
				else if (ent == "lt")   out += '<';
				else if (ent == "gt")   out += '>';
				else if (ent == "quot") out += '"';
				else if (ent == "apos") out += '\'';
				else if (ent == "nbsp") out += ' ';
				else if (ent == "#160") out += ' ';
				else if (!ent.empty() && ent[0] == '#') {
					// Numeric entity — decode.
					int code = 0;
					if (ent.size() > 1 && ent[1] == 'x')
						code = static_cast<int>(std::strtol(ent.c_str() + 2, nullptr, 16));
					else
						code = std::atoi(ent.c_str() + 1);
					if (code > 0 && code < 128) out += static_cast<char>(code);
					else out += '?';
				} else {
					// Unknown — pass through.
					out += '&'; out += ent; out += ';';
				}
				i = semi + 1;
				continue;
			}
		}
		out += html[i++];
	}

	// Collapse runs of 3+ blank lines to max 2.
	std::string result;
	result.reserve(out.size());
	int blankCount = 0;
	for (char c : out) {
		if (c == '\n') {
			++blankCount;
			if (blankCount <= 2) result += c;
		} else {
			blankCount = 0;
			result += c;
		}
	}
	return result;
}

// ── Unicode-aware measurement ────────────────────────────────────────────

namespace {

// Decode the UTF-8 codepoint starting at `i`, advancing `i` past it.
// A malformed lead or truncated sequence consumes one byte and yields
// U+FFFD, so bad input costs one column instead of an infinite loop.
uint32_t NextCodepoint(const std::string& s, size_t& i)
{
	const unsigned char c = static_cast<unsigned char>(s[i]);
	size_t   len = 1;
	uint32_t cp  = c;
	if      (c < 0x80)            { len = 1; cp = c; }
	else if ((c & 0xE0) == 0xC0)  { len = 2; cp = c & 0x1F; }
	else if ((c & 0xF0) == 0xE0)  { len = 3; cp = c & 0x0F; }
	else if ((c & 0xF8) == 0xF0)  { len = 4; cp = c & 0x07; }
	else                          { ++i; return 0xFFFD; }
	if (i + len > s.size())       { ++i; return 0xFFFD; }
	for (size_t k = 1; k < len; ++k) {
		const unsigned char cc = static_cast<unsigned char>(s[i + k]);
		if ((cc & 0xC0) != 0x80)  { ++i; return 0xFFFD; }
		cp = (cp << 6) | (cc & 0x3F);
	}
	i += len;
	return cp;
}

// Columns one codepoint occupies in a fixed-width grid. A trimmed-down
// wcwidth: the ranges cover what actually reaches a chat transcript —
// combining marks, zero-width controls, East Asian scripts, emoji —
// rather than chasing every Unicode block.
int ColsOf(uint32_t cp)
{
	// Zero width: joiners, variation selectors, BOM, and combining marks.
	if (cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0x2060
	    || cp == 0xFEFF)
		return 0;
	if ((cp >= 0x0300 && cp <= 0x036F)      // combining diacriticals
	    || (cp >= 0x1AB0 && cp <= 0x1AFF)
	    || (cp >= 0x1DC0 && cp <= 0x1DFF)
	    || (cp >= 0x20D0 && cp <= 0x20FF)
	    || (cp >= 0xFE00 && cp <= 0xFE0F)   // variation selectors
	    || (cp >= 0xFE20 && cp <= 0xFE2F))
		return 0;
	// Wide: CJK and friends, Hangul, fullwidth forms, emoji.
	if ((cp >= 0x1100 && cp <= 0x115F)
	    || (cp >= 0x2E80 && cp <= 0x303E)
	    || (cp >= 0x3041 && cp <= 0x33FF)
	    || (cp >= 0x3400 && cp <= 0x4DBF)
	    || (cp >= 0x4E00 && cp <= 0x9FFF)
	    || (cp >= 0xA000 && cp <= 0xA4CF)
	    || (cp >= 0xAC00 && cp <= 0xD7A3)
	    || (cp >= 0xF900 && cp <= 0xFAFF)
	    || (cp >= 0xFE30 && cp <= 0xFE4F)
	    || (cp >= 0xFF00 && cp <= 0xFF60)
	    || (cp >= 0xFFE0 && cp <= 0xFFE6)
	    || (cp >= 0x1F300 && cp <= 0x1FAFF)
	    || (cp >= 0x20000 && cp <= 0x3FFFD))
		return 2;
	return 1;
}

} // namespace


size_t DisplayCols(const std::string& utf8)
{
	size_t cols = 0;
	size_t i = 0;
	while (i < utf8.size())
		cols += static_cast<size_t>(ColsOf(NextCodepoint(utf8, i)));
	return cols;
}


std::string ClipCols(const std::string& utf8, size_t maxCols)
{
	size_t cols = 0;
	size_t i = 0;
	while (i < utf8.size()) {
		const size_t before = i;
		const int w = ColsOf(NextCodepoint(utf8, i));
		if (cols + static_cast<size_t>(w) > maxCols)
			return utf8.substr(0, before);
		cols += static_cast<size_t>(w);
	}
	return utf8;
}


bool IsThematicBreak(const std::string& line)
{
	size_t i = 0;
	// At most three columns of indent; four means a code block.
	while (i < line.size() && line[i] == ' ' && i < 3) ++i;
	if (i >= line.size()) return false;
	const char marker = line[i];
	if (marker != '-' && marker != '*' && marker != '_') return false;
	int count = 0;
	for (; i < line.size(); ++i) {
		if (line[i] == marker)   ++count;
		else if (line[i] != ' ' && line[i] != '\t' && line[i] != '\r')
			return false;
	}
	return count >= 3;
}


std::vector<InlineSpan> ParseInlineSpans(const std::string& text)
{
	std::vector<InlineSpan> spans;
	std::string buf;
	bool bold   = false;
	bool italic = false;

	// Close the span built so far under the CURRENT style. The style
	// lives outside the buffer on purpose: a toggle must not reset it.
	auto flush = [&]() {
		if (buf.empty()) return;
		InlineSpan span;
		span.text   = buf;
		span.bold   = bold;
		span.italic = italic;
		spans.push_back(span);
		buf.clear();
	};

	size_t i = 0;
	while (i < text.size()) {
		// `code` — verbatim inside, highest precedence. An unmatched
		// backtick is a literal backtick.
		if (text[i] == '`') {
			const size_t close = text.find('`', i + 1);
			if (close != std::string::npos) {
				flush();
				InlineSpan code;
				code.code = true;
				code.text = text.substr(i + 1, close - i - 1);
				if (!code.text.empty()) spans.push_back(code);
				i = close + 1;
				continue;
			}
		}
		// ** toggles bold, * toggles italic — but OPENING requires a
		// matching closer ahead, so a stray asterisk stays visible
		// instead of styling the rest of the cell. Closing always
		// toggles off.
		if (text[i] == '*') {
			const bool dbl = i + 1 < text.size() && text[i + 1] == '*';
			const std::string marker = dbl ? "**" : "*";
			const bool closing = dbl ? bold : italic;
			if (closing
			    || text.find(marker, i + marker.size())
			           != std::string::npos) {
				flush();
				if (dbl) bold   = !bold;
				else     italic = !italic;
				i += marker.size();
				continue;
			}
		}
		buf += text[i++];
	}
	flush();
	return spans;
}


std::string StripInlineMarkers(const std::string& text)
{
	std::string out;
	for (const InlineSpan& span : ParseInlineSpans(text))
		out += span.text;
	return out;
}


std::vector<size_t> FitColumns(const std::vector<size_t>& natural,
                               size_t available, size_t minCol)
{
	if (minCol == 0) minCol = 1;
	size_t total = 0;
	for (size_t w : natural) total += w;
	if (total <= available || natural.empty()) return natural;

	// Waterfill: repeatedly fix every column that fits inside the fair
	// share of what is left, then recompute the share for the rest. The
	// loop settles because each pass either fixes a column or stops.
	std::vector<size_t> out(natural.size(), 0);
	std::vector<bool>   fixed(natural.size(), false);
	size_t remaining = available;
	size_t flexible  = natural.size();
	bool changed = true;
	while (changed && flexible > 0) {
		changed = false;
		const size_t share = remaining / flexible;
		for (size_t i = 0; i < natural.size(); ++i) {
			if (fixed[i] || natural[i] > share) continue;
			out[i] = natural[i];
			fixed[i] = true;
			remaining -= natural[i];
			--flexible;
			changed = true;
		}
	}
	// The wide columns split what is left; the first few get the spare
	// column so nothing is wasted. Never below the floor — a column too
	// narrow to hold three characters is not a column.
	size_t share = flexible > 0 ? remaining / flexible : 0;
	size_t spare = flexible > 0 ? remaining % flexible : 0;
	for (size_t i = 0; i < natural.size(); ++i) {
		if (fixed[i]) continue;
		size_t w = share + (spare > 0 ? 1 : 0);
		if (spare > 0) --spare;
		out[i] = std::max(w, minCol);
	}
	return out;
}


std::vector<std::vector<InlineSpan>>
WrapSpans(const std::vector<InlineSpan>& spans, size_t width)
{
	if (width == 0) width = 1;
	std::vector<std::vector<InlineSpan>> lines;
	std::vector<InlineSpan> line;
	size_t lineCols = 0;

	auto breakLine = [&]() {
		lines.push_back(line);
		line.clear();
		lineCols = 0;
	};
	// Append a fragment to the current line, carrying its span's style.
	auto put = [&](const InlineSpan& style, const std::string& text) {
		if (text.empty()) return;
		if (!line.empty() && line.back().bold == style.bold
		    && line.back().italic == style.italic
		    && line.back().code == style.code) {
			line.back().text += text;
		} else {
			InlineSpan s = style;
			s.text = text;
			line.push_back(s);
		}
		lineCols += DisplayCols(text);
	};

	for (const InlineSpan& span : spans) {
		// Walk the span word by word; spaces stay with the line they end.
		size_t i = 0;
		while (i < span.text.size()) {
			const size_t sp   = span.text.find(' ', i);
			const size_t end  = sp == std::string::npos ? span.text.size()
			                                            : sp;
			std::string word  = span.text.substr(i, end - i);
			const bool hasSp  = sp != std::string::npos;
			i = hasSp ? sp + 1 : end;

			size_t wordCols = DisplayCols(word);
			if (lineCols > 0 && lineCols + wordCols > width) breakLine();
			// A word wider than a whole line is split on character
			// boundaries rather than overflowing the box.
			while (wordCols > width) {
				const std::string head = ClipCols(word, width);
				if (head.empty()) break;      // safety: never spin
				put(span, head);
				breakLine();
				word = word.substr(head.size());
				wordCols = DisplayCols(word);
			}
			put(span, word);
			// The space rides along unless it would end exactly at the
			// edge, where it carries no information.
			if (hasSp && lineCols + 1 <= width) put(span, " ");
		}
	}
	// Trailing spaces carry no information at a line's end.
	while (!line.empty() && !line.back().text.empty()
	       && line.back().text.back() == ' ') {
		line.back().text.pop_back();
		if (line.back().text.empty()) line.pop_back();
	}
	breakLine();
	return lines;
}

} // namespace md
