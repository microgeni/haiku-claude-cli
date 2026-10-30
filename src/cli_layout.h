#ifndef HAIKU_CLAUDE_CLI_CLI_LAYOUT_H
#define HAIKU_CLAUDE_CLI_CLI_LAYOUT_H

#include <cstddef>
#include <string>
#include <vector>

// cli_layout — the terminal transcript's visual grammar.
//
// Every row this module produces for the scrollback is *width
// independent*: a column-0 glyph, a fixed-width rule, never a
// full-width box or a right-aligned field. That is deliberate. Once a
// row has been printed the terminal owns it, and a row built to the
// width the terminal happened to have will re-wrap into garbage the
// moment the user drags the window. Width-dependent chrome belongs
// only in the live region (the status bar, which we redraw on
// SIGWINCH) — never here.
//
// The module is CLI-only: it is picked up by the terminal build's
// source wildcard and is absent from the GUI's explicit source list.
// Nothing in here may be called from a translation unit the GUI also
// links (api.cpp, tools.cpp); the terminal reaches it through
// TerminalSink, which is likewise CLI-only.
namespace cli_layout {

// ── layout selection ───────────────────────────────────────────────

// Modern is the glyph grammar described above. Classic restores the
// pre-existing "[tool: X -> N bytes]" meta lines for anyone who
// prefers them, and is what non-TTY / piped output always gets.
enum class Layout {
	Modern,
	Classic,
};

void   SetLayout(Layout layout);
Layout CurrentLayout();
bool   IsModern();

// Whether to emit SGR escapes. tui:: remains the authoritative source
// of colour policy; this module is *told* once at session start rather
// than calling into tui, which keeps it free of any dependency on the
// terminal layer and so unit-testable on its own.
void SetColorEnabled(bool on);
bool ColorEnabled();

// Parse a config string ("modern" / "classic"); unknown values and an
// empty string both mean Modern.
Layout LayoutFromString(const std::string& value);

// ── block framing ──────────────────────────────────────────────────
//
// Each block (user message, reasoning, answer) is framed the same way:
// a blank line, a bar, the content, a bar, a blank line. A closing bar
// leaves the trailing blank line *owed*; whatever prints next pays it.
// That is what keeps the transcript evenly spaced without ever
// printing two blank lines in a row.

// An opening bar. Accent for user messages and answers, dim for
// reasoning. Settles any gap owed by the previous block.
std::string Separator(bool accent);

// The bar closing a block. The blank line after it is owed to whoever
// prints next.
std::string ClosingSeparator(bool accent);

// Emit and clear a pending gap. Call this immediately before printing
// a row that is not itself an opening separator.
std::string TakeGap();

// ── transcript rows ────────────────────────────────────────────────

// A submitted user message: "❯ text".
std::string UserEcho(const std::string& text);

// The rows that open an answer: the accent bar, then the brand glyph
// and name, optionally followed by a dim timestamp.
std::string AnswerLabel(const std::string& timestamp = {});

// One streamed reasoning line: dim, unframed (the dim bar above it
// opens the block).
std::string ReasoningLine(const std::string& line);

// "∴ Thought for 3s · Planning the change", closing a reasoning block.
// `seconds` <= 0 omits the duration. The title is the reasoning's first
// bold heading, else its first sentence; it is omitted when it would
// merely repeat the whole reasoning back.
std::string ThoughtLine(double seconds, const std::string& text);

// One finished tool call:
//   "📖 Read calc.py  0.2s"
//   "✗ Bash pytest -q  0.4s [exit 1]"
// `detail` is the one-line argument summary (tools::ArgSummary).
// Durations under 0.1s are omitted as noise.
std::string ToolRow(const std::string& name,
                    const std::string& detail,
                    double             seconds,
                    bool               ok,
                    const std::string& note = {});

// Wrap one line of tool output so it hangs under its tool row behind a
// dim "│" gutter. Used for diffs and other multi-line tool detail.
std::string GutterLine(const std::string& line);

// The dim rule closing a turn:
//   "─ 12.4s · read 3 files · edited 1 file · 7:02 AM"
// Built from the per-turn counters below plus `seconds`.
std::string TurnFooter(double seconds);

// ── per-turn accounting ────────────────────────────────────────────
//
// TurnFooter summarises what the turn did. The counters live here
// because this module already sees every tool row, which keeps the
// call sites in session.cpp to a single BeginTurn()/TurnFooter() pair.
// Single-threaded by construction: the CLI runs one turn at a time and
// only the turn's own thread prints.

void BeginTurn();
void NoteTool(const std::string& name, bool ok);

} // namespace cli_layout

#endif // HAIKU_CLAUDE_CLI_CLI_LAYOUT_H
