#include "cli_layout.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <map>
#include <sstream>
#include <vector>
#include <string>

#include "md_text.h"

namespace cli_layout {

namespace {

// The rule is a fixed 40 columns, never the terminal's width. A
// 40-cell bar cannot re-wrap when the window is resized; a full-width
// one printed at 120 columns becomes two ragged rows at 80.
constexpr int kSeparatorWidth = 40;

// Claude orange — the same accent as the startup logo in session.cpp.
constexpr const char* kAccent = "\x1b[38;2;255;138;24m";
constexpr const char* kReset  = "\x1b[0m";
constexpr const char* kDim    = "\x1b[2m";
constexpr const char* kBold   = "\x1b[1m";
constexpr const char* kRed    = "\x1b[31m";
constexpr const char* kAmber  = "\x1b[33m";

// A reasoning title longer than this is elided.
constexpr std::size_t kTitleMax = 72;

// The layout only ever becomes Modern when an interactive session opts
// in (session::RunInteractive, TTY only). Defaulting to Classic keeps
// one-shot and piped output byte-identical to the pre-glyph CLI, so
// anything parsing it is unaffected.
Layout g_layout = Layout::Classic;

// True when a closing separator has left a blank line owed. See the
// header's note on block framing.
bool g_gapPending = false;

// Per-turn tool counters feeding TurnFooter().
struct TurnCounters {
	int reads    = 0;
	int edits    = 0;
	int searches = 0;
	int commands = 0;
	int others   = 0;
	int failures = 0;
};

TurnCounters g_turn;

bool g_color = true;

// Wrap `s` in an SGR sequence only when colour is enabled, so a piped
// or NO_COLOR session gets clean text.
std::string Paint(const char* sgr, const std::string& s)
{
	if (!g_color) return s;
	return std::string(sgr) + s + kReset;
}

// The glyph leading a tool row.
//
// Every entry is a single-column BMP symbol, and that is a hard
// constraint on two counts:
//
//  1. Font coverage. Haiku's Terminal has no glyphs for the astral
//     plane (U+1F300+ emoji), which render as nothing at all. An
//     earlier version of this table used 📖/💻/👥 and printed blanks.
//     BMP geometric shapes (U+25xx) and dingbats (U+27xx) are present
//     in the stock mono font — the separator rules, "❯" and "∴" have
//     always rendered, which is what proves the block is safe.
//
//  2. Alignment. All of them are one column, so GlyphCell's cell is
//     uniformly two columns and stacked tool rows line up without this
//     module measuring anything.
//
// If you add a tool here, keep it inside the BMP and keep it
// single-width, or tool rows go ragged and may not render at all.
// tests/visual/glyph_width_probe.cpp prints a catalogue of candidates
// with their measured advance; the unit test enforces the invariant.
const char* ToolGlyph(const std::string& name)
{
	static const std::map<std::string, const char*> kGlyphs = {
		{ "Read",           "\xE2\x96\xA4" }, // ▤ U+25A4 lined square
		{ "Write",          "\xE2\x9C\x8E" }, // ✎ U+270E pencil
		{ "Edit",           "\xE2\x9C\x8E" }, // ✎
		{ "Bash",           "$"            }, // plain ASCII, one column
		{ "ReadOnlyShell",  "$"            },
		{ "Glob",           "\xE2\x97\x87" }, // ◇ U+25C7 white diamond
		{ "Grep",           "\xE2\x97\x8B" }, // ○ U+25CB white circle
		{ "Query",          "\xE2\x97\x8E" }, // ◎ U+25CE bullseye
		{ "WebFetch",       "\xE2\x8A\x95" }, // ⊕ U+2295 circled plus
		{ "WebSearch",      "\xE2\x8A\x95" }, // ⊕
		{ "Task",           "\xE2\x96\xB6" }, // ▶ U+25B6 play
		{ "StartTask",      "\xE2\x96\xB6" }, // ▶
		{ "TaskStatus",     "\xE2\x96\xB7" }, // ▷ U+25B7 hollow play
		{ "Skill",          "\xE2\x9C\xA6" }, // ✦ U+2726 black star
		{ "WriteSkill",     "\xE2\x9C\xA6" }, // ✦
		{ "TodoRead",       "\xE2\x9C\x93" }, // ✓ U+2713 check
		{ "TodoWrite",      "\xE2\x9C\x93" }, // ✓
		{ "ReadAttr",       "\xE2\x97\x89" }, // ◉ U+25C9 fisheye
		{ "WriteAttr",      "\xE2\x97\x89" }, // ◉
		{ "IndexAttr",      "\xE2\x97\x89" }, // ◉
		{ "Ask",            "\xE2\x80\xB9" }, // ‹ U+2039 single quote-left
		{ "Assign",         "\xE2\x96\xAA" }, // ▪ U+25AA small black square
		{ "Report",         "\xE2\x96\xA6" }, // ▦ U+25A6 filled square
	};
	const auto it = kGlyphs.find(name);
	// ● U+25CF — same block, so an unknown tool stays aligned.
	return it == kGlyphs.end() ? "\xE2\x97\x8F" : it->second;
}

// The mark shown instead of the tool glyph when a call failed.
// U+00D7 multiplication sign: Latin-1 Supplement, so font coverage is
// as close to guaranteed as a non-ASCII codepoint gets, and it is
// single-column BMP like every ToolGlyph so a failed row keeps the
// column. U+2717 was tried first and rendered badly on Haiku.
constexpr const char* kFailGlyph = "\xC3\x97";


// decoration markdown headings leave behind.
std::string Collapse(const std::string& s)
{
	std::istringstream iss(s);
	std::string        word;
	std::string        out;
	while (iss >> word) {
		if (!out.empty()) out += ' ';
		out += word;
	}
	const auto first = out.find_first_not_of("*# ");
	if (first == std::string::npos) return {};
	const auto last = out.find_last_not_of("*# ");
	return out.substr(first, last - first + 1);
}

// A reasoning block's title: its first **bold** heading, else its
// first sentence.
std::string FullTitle(const std::string& text)
{
	const auto open = text.find("**");
	if (open != std::string::npos) {
		const auto close = text.find("**", open + 2);
		if (close != std::string::npos)
			return Collapse(text.substr(open + 2, close - open - 2));
	}
	// First sentence: up to a terminator followed by whitespace, or the
	// first newline, whichever comes first.
	for (std::size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\n') return Collapse(text.substr(0, i));
		if ((c == '.' || c == '!' || c == '?')
		    && i + 1 < text.size()
		    && std::isspace(static_cast<unsigned char>(text[i + 1])))
			return Collapse(text.substr(0, i + 1));
	}
	return Collapse(text);
}

// Truncate to kTitleMax display columns, appending an ellipsis.
std::string Elide(const std::string& s)
{
	if (s.size() <= kTitleMax) return s;
	std::string out = s.substr(0, kTitleMax - 1);
	while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())))
		out.pop_back();
	return out + "\xE2\x80\xA6"; // …
}

// "3 files" / "1 file".
std::string Plural(int n, const char* singular, const char* plural)
{
	return std::to_string(n) + " " + (n == 1 ? singular : plural);
}

// Display columns of `s`, ignoring SGR escapes. The status row
// right-aligns, so a colour escape counted as text would push the row
// over and wrap it.
int Cols(const std::string& s)
{
	std::string plain;
	plain.reserve(s.size());
	bool inEsc = false;
	for (const char ch : s) {
		if (inEsc) { if (ch == 'm') inEsc = false; continue; }
		if (ch == '\x1b') { inEsc = true; continue; }
		plain += ch;
	}
	return static_cast<int>(md::DisplayCols(plain));
}

// "claude-sonnet-4-6-20250219" → "sonnet-4-6". The vendor prefix and
// the trailing build date are noise in a status row where every column
// is contested.
std::string ShortModel(const std::string& model)
{
	std::string out = model;
	const std::string prefix = "claude-";
	if (out.rfind(prefix, 0) == 0) out = out.substr(prefix.size());
	// Strip a trailing -YYYYMMDD.
	if (out.size() > 9) {
		const std::string tail = out.substr(out.size() - 9);
		if (tail[0] == '-'
		    && tail.find_first_not_of("0123456789", 1) == std::string::npos)
			out = out.substr(0, out.size() - 9);
	}
	return out;
}

// Compact token count: 940, 9.4k, 94k, 1.2M.
std::string CompactTokens(int n)
{
	char buf[16];
	if (n < 1000)      { std::snprintf(buf, sizeof(buf), "%d", n); }
	else if (n < 10000){ std::snprintf(buf, sizeof(buf), "%.1fk", n / 1000.0); }
	else if (n < 1000000) { std::snprintf(buf, sizeof(buf), "%dk", n / 1000); }
	else               { std::snprintf(buf, sizeof(buf), "%.1fM", n / 1000000.0); }
	return buf;
}

// The context gauge, as a fraction of the model's window.
//
// Built from U+2588 and plain spaces inside brackets — the same idiom
// RenderBar() in stats.cpp has always shipped for /stats, so the one
// non-ASCII glyph involved is already proven on this terminal. A
// second shade (U+2591) would look better and is not worth an
// unverified codepoint.
const char* ContextStyle(double pct);

std::string ContextGauge(double pct)
{
	constexpr int kCells = 8;
	if (pct < 0.0)   pct = 0.0;
	if (pct > 100.0) pct = 100.0;
	const int filled = static_cast<int>(pct * kCells / 100.0 + 0.5);
	std::string bar = "[";
	for (int i = 0; i < filled; ++i)          bar += "\xE2\x96\x88"; // █
	for (int i = 0; i < kCells - filled; ++i) bar += ' ';
	bar += "]";
	return Paint(ContextStyle(pct), bar);
}

// Context pressure reads green/amber/red, so a filling window is
// noticeable before auto-compact fires at 80%.
const char* ContextStyle(double pct)
{
	if (pct >= 85.0) return kRed;
	if (pct >= 65.0) return kAmber;
	return kDim;
}

} // namespace

// ── layout selection ───────────────────────────────────────────────

void SetLayout(Layout layout) { g_layout = layout; }

Layout CurrentLayout() { return g_layout; }

bool IsModern() { return g_layout == Layout::Modern; }

void SetColorEnabled(bool on) { g_color = on; }

bool ColorEnabled() { return g_color; }

Layout LayoutFromString(const std::string& value)
{
	std::string lowered;
	lowered.reserve(value.size());
	for (const char c : value)
		lowered += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return lowered == "classic" ? Layout::Classic : Layout::Modern;
}

// ── block framing ──────────────────────────────────────────────────

std::string Separator(bool accent)
{
	g_gapPending = false;
	// Box-drawing light horizontal, one per column.
	std::string rule;
	rule.reserve(kSeparatorWidth * 3);
	for (int i = 0; i < kSeparatorWidth; ++i) rule += "\xE2\x94\x80"; // ─
	return Paint(accent ? kAccent : kDim, rule);
}

std::string ClosingSeparator(bool accent)
{
	std::string bar = Separator(accent);
	g_gapPending = true;
	return bar;
}

std::string TakeGap()
{
	const bool owed = g_gapPending;
	g_gapPending = false;
	return owed ? "\n" : "";
}

// ── transcript rows ────────────────────────────────────────────────

std::string UserEcho(const std::string& text)
{
	const std::string glyph = Paint(kAccent, "\xE2\x9D\xAF"); // ❯
	return glyph + " " + Paint(kBold, text);
}

std::string AnswerLabel(const std::string& timestamp)
{
	// U+2733 (✳ eight-spoked asterisk) used to lead this line but, like
	// the U+2736-273D star glyphs the spinner used to use, its rendered
	// pixels bleed past the terminal cell boundary in Haiku Terminal's
	// default font -- here the overhang clipped the first letter(s) of
	// "Claude" immediately after it. U+25C6 (black diamond) is a BMP
	// geometric shape, the same family as the tool-row glyphs already
	// proven safe, and sits cleanly within its cell.
	std::string out = "\n" + Separator(true) + "\n";
	out += Paint(kAccent, "\xE2\x97\x86 Claude"); // ◆ Claude
	if (!timestamp.empty()) out += " " + Paint(kDim, timestamp);
	return out;
}

std::string ReasoningLine(const std::string& line)
{
	return Paint(kDim, line);
}

std::string ThoughtLine(double seconds, const std::string& text)
{
	// A title that *is* the whole reasoning would just repeat the text
	// printed immediately above it.
	const std::string title = FullTitle(text);
	const bool        whole = title == Collapse(text);

	std::string body;
	if (seconds > 0.0) {
		char buf[48];
		std::snprintf(buf, sizeof(buf), "Thought for %.0fs", seconds);
		body = buf;
	} else {
		body = "Thought";
	}
	if (!whole && !title.empty()) body += " \xC2\xB7 " + Elide(title); // ·

	if (!g_color) return "\xE2\x88\xB4 " + body;           // ∴
	return std::string("\x1b[2;3m") + "\xE2\x88\xB4 " + body + kReset;
}

std::string ToolRow(const std::string& name,
                    const std::string& detail,
                    double             seconds,
                    bool               ok,
                    const std::string& note)
{
	std::string row;
	// Glyph then one separator space. No padding arithmetic: every
	// glyph in the table is a single-column BMP symbol, an invariant
	// the unit test enforces, so the tool name always lands in the same
	// column. Enforcing it in a test rather than compensating at
	// runtime means a bad glyph fails the build instead of quietly
	// widening every row.
	row += ok ? std::string(ToolGlyph(name)) : Paint(kRed, kFailGlyph);
	row += " " + Paint(kBold, name);
	if (!detail.empty()) row += " " + detail;
	if (seconds >= 0.1) {
		char buf[32];
		std::snprintf(buf, sizeof(buf), "%.1fs", seconds);
		row += "  " + Paint(kDim, buf);
	}
	if (!note.empty())
		row += " " + (ok ? Paint(kDim, "[" + note + "]")
		                 : Paint(kRed, "[" + note + "]"));
	return row;
}

std::string GutterLine(const std::string& line)
{
	const std::string gutter = Paint(kDim, "\xE2\x94\x82"); // │
	return line.empty() ? gutter : gutter + " " + line;
}

std::string TurnFooter(double seconds)
{
	std::vector<std::string> parts;

	if (seconds > 0.0) {
		char buf[32];
		if (seconds < 60.0) std::snprintf(buf, sizeof(buf), "%.1fs", seconds);
		else                std::snprintf(buf, sizeof(buf), "%dm%02ds",
		                                  static_cast<int>(seconds) / 60,
		                                  static_cast<int>(seconds) % 60);
		parts.emplace_back(buf);
	}
	if (g_turn.reads)    parts.emplace_back("read "     + Plural(g_turn.reads, "file", "files"));
	if (g_turn.edits)    parts.emplace_back("edited "   + Plural(g_turn.edits, "file", "files"));
	if (g_turn.searches) parts.emplace_back(Plural(g_turn.searches, "search", "searches"));
	if (g_turn.commands) parts.emplace_back(Plural(g_turn.commands, "command", "commands"));
	if (g_turn.others)   parts.emplace_back(Plural(g_turn.others, "tool", "tools"));
	if (g_turn.failures) parts.emplace_back(Plural(g_turn.failures, "failure", "failures"));

	// Local wall-clock time as "7:02 AM". Formatted by hand because
	// strftime's %l (hour, space-padded, no leading zero) is a GNU
	// extension that ISO C++ does not sanction and gcc warns about.
	const std::time_t now = std::time(nullptr);
	std::tm           tmv {};
	std::string       stamp;
	if (localtime_r(&now, &tmv) != nullptr) {
		int hour = tmv.tm_hour % 12;
		if (hour == 0) hour = 12;
		char buf[32];
		std::snprintf(buf, sizeof(buf), "%d:%02d %s",
		              hour, tmv.tm_min, tmv.tm_hour < 12 ? "AM" : "PM");
		stamp = buf;
	}
	if (!stamp.empty()) parts.emplace_back(stamp);

	std::string body;
	for (const auto& p : parts) {
		if (!body.empty()) body += " \xC2\xB7 "; // ·
		body += p;
	}
	return TakeGap() + Paint(kDim, "\xE2\x94\x80 " + body); // ─
}

// ── per-turn accounting ────────────────────────────────────────────

void BeginTurn() { g_turn = TurnCounters{}; }
void NoteTool(const std::string& name, bool ok)
{
	if (!ok) { ++g_turn.failures; return; }

	if (name == "Read" || name == "ReadAttr")
		++g_turn.reads;
	else if (name == "Write" || name == "Edit" || name == "WriteAttr"
	         || name == "WriteSkill")
		++g_turn.edits;
	else if (name == "Grep" || name == "Glob" || name == "Query"
	         || name == "WebSearch" || name == "WebFetch")
		++g_turn.searches;
	else if (name == "Bash" || name == "ReadOnlyShell")
		++g_turn.commands;
	else
		++g_turn.others;
}

// ── status row ─────────────────────────────────────────────────────

std::string KeyHints(bool busy)
{
	// One compact form, deliberately not a tiered or width-adaptive
	// one. Both of those were tried: a segment that changes size based
	// on leftover room steals columns from the segments behind it, so
	// widening the terminal could drop the token counts or shrink the
	// hints back down. A fixed-width segment at a fixed priority is
	// what keeps the row monotonic, and the full key list belongs in
	// /help and the welcome banner anyway.
	//
	// Only ever advertise what actually works. "@ files" and "! shell"
	// are hermes affordances this CLI does not have yet; printing them
	// would be a promise the prompt cannot keep.
	const auto key = [](const char* k, const char* what) {
		return Paint(kBold, k) + Paint(kDim, std::string(" ") + what);
	};
	const std::string dot = Paint(kDim, " \xC2\xB7 ");

	if (busy)
		return key("enter", "queue") + dot + key("ctrl+x", "amend")
		     + dot + key("ctrl+c", "stop");
	return key("/", "commands") + dot + key("tab", "complete");
}

std::string StatusRow(const StatusInfo& info, int width)
{
	if (width <= 0) width = 80;

	const std::string dot = Paint(kDim, " \xC2\xB7 "); // ·

	// A segment's place on screen and its claim on scarce columns are
	// two different orderings, so both are explicit.
	//
	// Filling takes a strict *prefix* of the priority order — it stops
	// at the first segment that does not fit rather than skipping it
	// and trying cheaper ones. That is what makes the row monotonic:
	// the set on screen at one width is always a subset of the set at
	// any greater width, so dragging a window wider only ever adds.
	// Skipping broke that (68k/200k appeared at 51 columns, vanished at
	// 137 when the longer cwd segment displaced it), and a status row
	// that loses information as the terminal grows is disorienting.
	//
	// Priorities therefore run cheapest-useful first, with the long
	// path last; `order` is where each lands on screen.
	struct Seg {
		int         priority = 0;
		int         order    = 0;
		std::string text;
		bool        right    = false;
		bool        shown    = false;
	};
	std::vector<Seg> segs;
	auto add = [&segs](int priority, int order, std::string text,
	                   bool right = false) {
		if (!text.empty())
			segs.push_back({ priority, order, std::move(text), right, false });
	};

	add(0, 0, Paint(kAccent, "\xE2\x96\xA3") + " "          // ▣
	          + Paint(kBold, ShortModel(info.model)));

	if (info.busy && !info.activity.empty()) {
		std::string act = info.activity;
		if (info.elapsed >= 1.0) {
			char buf[32];
			std::snprintf(buf, sizeof(buf), " %.0fs", info.elapsed);
			act += buf;
		}
		add(1, 1, Paint(kDim, act));
	}
	// A draft being typed during the turn, or one already queued with
	// Tab. Ranked just behind the activity: while you are typing blind
	// this is the only confirmation that the keystrokes are landing.
	if (!info.draft.empty())
		add(1, 1, Paint(kBold, "queue> ") + Paint(kDim, info.draft));
	// Messages already lined up. Ranked high: work the user has handed
	// over and is relying on being sent must not be invisible.
	if (info.queued > 0)
		add(2, 2, Paint(kBold, std::to_string(info.queued) + " queued"));

	if (info.contextWindow > 0 && info.contextTokens > 0) {
		const double pct = 100.0 * info.contextTokens / info.contextWindow;
		char buf[16];
		std::snprintf(buf, sizeof(buf), "%.0f%%", pct);
		add(2, 2, ContextGauge(pct) + " " + Paint(ContextStyle(pct), buf));
		add(6, 3, Paint(kDim, CompactTokens(info.contextTokens) + "/"
		                + CompactTokens(info.contextWindow)));
	}
	if (info.turnCount > 0)
		add(3, 4, Paint(kDim, "turn " + std::to_string(info.turnCount)));
	if (info.sessionInput > 0 || info.sessionOutput > 0)
		add(4, 5, Paint(kDim, "\xE2\x86\x91 " + CompactTokens(info.sessionInput)
		                + " \xE2\x86\x93 " + CompactTokens(info.sessionOutput)));
	// The hints earn their columns ahead of the path: knowing what the
	// keys do is worth more than knowing where you are.
	add(5, 7, KeyHints(info.busy), /*right=*/true);
	if (!info.cwd.empty()) {
		std::string where = info.cwd;
		if (!info.gitBranch.empty()) where += " (" + info.gitBranch + ")";
		add(7, 6, Paint(kDim, where));
	}

	// Badges are live mode state, pinned right and exempt from the
	// prefix fill: they drop only if they cannot coexist with the model.
	std::string badges = info.badges;
	if (!badges.empty() && Cols(segs[0].text) + Cols(badges) + 3 > width)
		badges.clear();

	std::vector<Seg*> byPriority;
	for (auto& s : segs) byPriority.push_back(&s);
	std::sort(byPriority.begin(), byPriority.end(),
	          [](const Seg* a, const Seg* b) { return a->priority < b->priority; });

	// `used` counts everything claimed so far plus the single blank
	// column that must separate the two halves.
	int used = 1 + (badges.empty() ? 0 : Cols(badges) + 1);
	for (Seg* s : byPriority) {
		const int sep  = (used == 1) ? 0 : 3; // separator columns
		const int need = sep + Cols(s->text);
		if (used + need + 1 > width) break;   // prefix, not a filter
		s->shown = true;
		used += need;
	}

	// Render: left half in display order, right half pinned to the end.
	std::sort(segs.begin(), segs.end(),
	          [](const Seg& a, const Seg& b) { return a.order < b.order; });
	std::string out   = " ";
	std::string right = badges;
	bool        first = true;
	for (const Seg& s : segs) {
		if (!s.shown) continue;
		if (s.right) {
			if (!right.empty()) right += dot;
			right += s.text;
			continue;
		}
		if (!first) out += dot;
		out += s.text;
		first = false;
	}

	if (right.empty()) return out;

	// Pad so the row is exactly `width` columns: no trailing space, or
	// the total would overshoot by one.
	const int gap = width - Cols(out) - Cols(right);
	out += std::string(gap > 0 ? gap : 1, ' ');
	out += right;
	return out;
}

} // namespace cli_layout