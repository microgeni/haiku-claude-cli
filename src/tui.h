#ifndef HAIKU_CLAUDE_CLI_TUI_H
#define HAIKU_CLAUDE_CLI_TUI_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tui {

// Called once at startup to snapshot whether stdout supports ANSI colors,
// honoring NO_COLOR, CLICOLOR=0, and isatty(stdout). User flags
// (--plain / --color) then override the snapshot via SetColorEnabled.
void Init();

bool ColorEnabled();
void SetColorEnabled(bool on);

// Current terminal width in columns (TIOCGWINSZ). Returns 0 when
// stdout isn't a TTY. Re-reads TIOCGWINSZ on every call after a
// SIGWINCH has been delivered (cheap — a single ioctl) and caches
// the result in between. Safe to call concurrently with any
// streaming output.
int TerminalWidth();

// Current terminal height in rows (TIOCGWINSZ). Same cache and
// refresh behavior as TerminalWidth().
int TerminalRows();

// Installs a SIGWINCH handler that marks the cached terminal
// dimensions dirty so the next TerminalWidth()/TerminalRows()
// call re-reads TIOCGWINSZ. Call once at startup after init();
// no-op when stdout isn't a TTY.
void InstallSigwinchHandler();

// Concurrent turn-output interception.
// The synchronous REPL turn writes streamed output directly to stdout
// on the main thread; the user cannot type while it runs, so no output
// interceptor is needed.

// Park the cursor at the scroll-region bottom (chat_bottom = N-4) so
// SelectOption() can render the permission menu above the "> " input
// line.  The restricted DECSTBM region (1..chat_bottom) is intentionally
// kept active: with it, the \n emissions that reserve menu space scroll
// within the chat area rather than overwriting the status-bar rows.
// RestoreScrollRegion() re-establishes the 1..chat_bottom region and
// redraws the status bar.  Both are no-ops when no status bar is
// installed (safe to call always).  Must be called BEFORE SelectOption();
// RestoreScrollRegion() must be called AFTER SelectOption().
void SuspendScrollRegion();
void RestoreScrollRegion();

// Fixed-bottom status frame. Carves off the bottom two rows of
// the terminal via DECSTBM scroll region:
//
//     row (rows-1): dim horizontal rule ──────…──
//     row (rows):   status bar content
//
// Chat history and the libedit prompt live in the remaining
// rows (1..rows-2) and scroll normally. The status bar stays
// fixed across streaming output, resize events, and prompt
// redraws.
//
// init_status_bar is idempotent; calling it a second time
// re-reads dimensions and redraws. No-op on non-TTY.
void InstallStatusBar(const std::string& initial_status = {});

// Update the status bar content and redraw immediately. Empty
// string clears the row but leaves the frame installed.
void SetStatusBar(const std::string& status);

// Re-read terminal dimensions, re-set the DECSTBM scroll
// region, and redraw the fixed rows. Called from the main REPL
// loop when ConsumeResizePending() returns true, and also
// directly by the SIGWINCH handler path.
void RedrawStatusBar();

// Serialise terminal writes.
//
// Once a turn streams from a worker thread while libedit keeps the
// prompt live on the main thread, two threads write to the same fd.
// An interleaved write can split an escape sequence down the middle,
// which corrupts the display rather than merely reordering text. Every
// multi-byte write that matters takes this lock.
//
// Recursive, because the status-bar path and the streaming path both
// take it and one can call the other.
class OutputLock {
public:
	OutputLock();
	~OutputLock();
	OutputLock(const OutputLock&)            = delete;
	OutputLock& operator=(const OutputLock&) = delete;
};

// Install a callback that recomposes the status row's text and calls
// SetStatusBar() with it. Lets live state that changes mid-turn (the
// queued-draft indicator, the queued-message count) reach the screen.
//
// The hook runs on the main thread from the streaming path
// (RecomposeStatusThrottled) and on the Esc guard's thread when a
// message is queued (RecomposeStatusNow). Whatever it reads must
// therefore not be written while a turn is in flight.
void SetStatusRecomposeHook(std::function<void()> hook);

// Run the recompose hook, at most a few times a second. Cheap to call
// per streamed chunk; a no-op when no hook is installed.
void RecomposeStatusThrottled();

// Run the recompose hook immediately. For a change the user has just
// caused and is looking for — a message queued with Enter — which may
// happen during a tool call, when nothing is streaming and the
// throttled path would not run until the tool returned.
void RecomposeStatusNow();

// Non-zero if the SIGWINCH handler has fired since the last
// call. Resets to zero on read. Used by the REPL loop to
// trigger a redraw between prompts without touching signal
// handlers directly.
int ConsumeResizePending();

// Tear down the status frame: restore the full scroll region,
// clear the fixed rows, and move the cursor below them so the
// shell's next output doesn't overwrite a stale footer.
// Safe to call even when the frame was never installed.
void TeardownStatusBar();

// Emit an in-chat dim horizontal rule the full width of the
// current terminal followed by a newline. Meant to be called
// from the REPL loop right before each prompt to visually
// separate the previous turn from the next one. No-op on
// non-TTY / non-color.
//
// When the fixed-bottom status frame is active this is a no-op
// since the frame provides fixed rules above and below the
// input row — duplicating them in-chat would clutter the
// scroll history.
void EmitChatRule();

// Position the cursor on the fixed input row of the status
// frame (row N-2) and clear it so libedit starts with a clean
// line. No-op when the frame isn't active — the caller just
// lets libedit draw wherever the cursor currently is.
void PositionCursorForInput();

// Immediately clear the fixed input row after the user presses
// Enter. Moves to the input row, erases it, then returns the
// cursor to the chat scroll region so subsequent output (spinner,
// streamed reply) lands in the right place. Call this right after
// ReadMessage() returns so the submitted text doesn't linger on
// the input row for the duration of the turn. No-op when the
// status frame isn't active.
void ClearInputRow();

// Write `prompt` to the fixed input row (N-2) so it is visible
// while libedit is blocked waiting for the next keypress (e.g.
// after a remote-control Telegram turn blanked the row). The cursor
// is left just after the prompt text. libedit will naturally
// overwrite this on its next redraw. No-op when frame is inactive.
void RepaintInputRow(const std::string& prompt);

// Draw a live draft on the fixed input row and leave the hardware
// cursor inside it, so the row behaves like a prompt while a turn is
// still streaming above it.
//
// `cursorByte` is a byte offset into `text`; the cursor is drawn in
// reverse video at that character. When the text is wider than the row
// it scrolls horizontally to keep the cursor visible.
//
// The cursor is drawn rather than placed: leaving the *hardware*
// cursor on this row makes the streaming path write over the draft,
// because it writes wherever the cursor is. Like the status frame,
// this is a balanced DECSC/DECRC pair, so it borrows the terminal
// cursor and puts it back and a half-written streamed line survives.
// Takes OutputLock, so it cannot interleave with streamed output.
void DrawDraftRow(const std::string& prompt,
                  const std::string& text,
                  std::size_t        cursorByte);

// Tell the status frame how to find the live draft.
//
// Every status-bar update repaints the whole fixed frame, including
// row N-2, so without this the draft was blanked several times a
// second and the prompt looked permanently overwritten. The provider
// fills prompt/text/cursor and returns false when no draft is active.
void SetDraftProvider(
	std::function<bool(std::string&, std::string&, std::size_t&)> provider);

// Position the cursor at the bottom of the scroll region
// (row N-4 when the 4-row frame is active) so subsequent stdout
// writes flow into the chat history area instead of bleeding
// into the fixed rows. No-op when the frame isn't active.
void PositionCursorForChat();

// Show / hide the terminal cursor via DECTCEM (\e[?25h / \e[?25l).
// Used to suppress cursor-bouncing during streaming output
// so the cursor appears steady and only reappears at the
// prompt. No-op on non-TTY / non-color.
void HideCursor();
void ShowCursor();

// Declares that something else (the live-prompt EscInterruptGuard) owns
// hardware cursor visibility for the rest of the current turn: it will
// keep the cursor hidden and is the only thing that gets to show it
// again, once the turn genuinely ends and control is back at the real
// prompt. While this is set, Spinner and ClaudePrompt() skip their own
// unconditional "restore visibility" step instead of showing it only
// for the guard to hide it again on its next poll tick — the live draft
// row's reverse-video block is the only cursor that should ever be on
// screen during a turn, with no flicker. Idempotent; safe to call from
// any thread.
void SetGuardOwnsCursor(bool owns);

// Expand the fixed input area upward by one row to keep a completed
// continuation line visible.  Called by repl::ReadMessage() each time
// the user presses Ctrl+J / Alt+Enter (soft-newline).
//
// `completedLine` is the text the user just finished (the raw string
// from ReadLine(), without any trailing backslash).  It is reprinted
// with a dim "· " prefix so it looks like frozen history rather than
// the active prompt.
//
// Each call shrinks the DECSTBM scroll region by one row, moves the
// top separator one row up, and positions libedit at the new input
// row.  No-op when the terminal is too short for further expansion or
// when the status frame is not active.
void ExpandInputArea(const std::string& completedLine);

// Collapse the expanded input area back to the single default input row.
// Called by repl::ReadMessage() after the message is sent or cancelled.
// Wipes every expanded row, redraws the canonical top separator (N-3),
// and restores the full DECSTBM scroll region.  No-op when no expansion
// is in effect.
void CollapseInputArea();

// Interactive vertical menu. Renders `options` as a numbered list:
//
//     1. Yes, allow once
//     2. Always allow this session
//     3. No, deny
//
// The currently selected option is highlighted in bold+cyan; others
// are dim. The user navigates with Up/Down arrows and confirms with
// Enter, or jumps directly to an option with its number key (1..N).
// Pressing Esc or 'n' (if present) selects the last option (deny).
//
// Returns the 0-based index of the chosen option, or `options.size()-1`
// on Esc / interrupt.
//
// When `heading` is non-empty it is rendered as the first line of the
// owned block (bold on TTY). On selection the entire block — heading
// plus all option rows — is erased and replaced with a single compact
// summary line:  "<heading> → <chosen label>"  so scroll history stays
// informative without the full menu cluttering it.
//
// Temporarily puts stdin into raw mode for single-keypress reads,
// restoring it on return. Works inside the fixed-bottom status frame
// (renders in the scroll region, reads at the input row) or standalone.
// Falls back to a plain numbered prompt on non-TTY stdout.
// Display an arrow-key selection menu and return the chosen 0-based index.
// If cancel is non-null, SelectOption polls it roughly every 100 ms via
// VMIN=0/VTIME=1 and returns -1 immediately when *cancel becomes true,
// leaving the menu block intact so the caller can erase it.
//
// pre_lines: number of lines already printed above the menu (e.g. a tool
// preview) that should be erased together with the menu block when the
// user makes a selection. Those lines are scrolled up into the erase pass
// so the entire question disappears and is replaced by the compact summary.
int SelectOption(const std::vector<std::string>& options,
				  const std::string& heading = {},
				  std::atomic<bool>* cancel  = nullptr,
				  int                pre_lines = 0);

std::string Bold(const std::string& s);
std::string Dim(const std::string& s);
std::string Italic(const std::string& s);

std::string Red(const std::string& s);
std::string Green(const std::string& s);
std::string Yellow(const std::string& s);
std::string Blue(const std::string& s);
std::string Magenta(const std::string& s);
std::string Cyan(const std::string& s);
// Muted() = dim + bright-black, the consistent "darker gray" used
// on the rule lines framing the input row and on the status-row
// fields (except the model name and the Remote-Control label,
// which get their own color so they stand out).
std::string Muted(const std::string& s);

// Semantic wrappers. These return the full string to print (including
// trailing reset), or a plain equivalent when color is off.
std::string UserPrompt();              // "you> "
std::string ClaudePrompt();            // "claude> "
std::string ContinuationPrompt();      // "... " for multi-line input
std::string Meta(const std::string& s); // dim bracketed note
std::string ErrorLabel();              // bold red "error:"

// Count the visible terminal columns occupied by s, skipping ANSI SGR
// escape sequences (which are zero-width) and handling UTF-8 multi-byte
// sequences. Used by FormatStatusRow (main.cpp) and table-cell padding
// (tui.cpp) so the same logic applies everywhere without duplication.
int DisplayWidth(const std::string& s);

// Infer a language tag from a file path by looking at its extension.
// Returns a canonical tag string ("cpp", "python", "bash", "json",
// "rust", …) or an empty string when the extension is unrecognised.
// Intended for use with HighlightCode() when the language is not
// explicitly known (e.g. in the Write/Edit permission preview).
std::string LangFromPath(const std::string& path);

// Apply syntax highlighting to a single source line for the given
// language tag. Returns the line with embedded ANSI SGR escapes, or
// the plain line when color is disabled or the language is unknown.
// The tag must be a canonical string as returned by LangFromPath()
// (or a fence tag such as "c++", "sh", "py", etc.).
std::string HighlightCode(const std::string& lang, const std::string& line);

// DiffRemoved / DiffAdded: render a full diff row with the background
// colour extending to the end of the terminal line, matching Claude
// Code's style exactly.
//
//   DiffRemoved — dark-red bg rgb(61,1,0)
//     marker (line number + "-"): muted-red fg rgb(220,90,90)
//     content (source text):      near-white fg rgb(248,248,242)
//
//   DiffAdded   — dark-green bg rgb(2,40,0), green fg rgb(80,200,80)
//     entire row uses the same green fg.
//
// The \x1b[K (erase-to-EOL) fills the background to the right margin.
// Resets fg+bg with \x1b[39m\x1b[49m at the end.
std::string DiffRemoved(const std::string& marker, const std::string& content);
std::string DiffAdded(const std::string& marker, const std::string& content);

// Forward declaration so MarkdownRenderer can reference Spinner.
class Spinner;

// Incremental markdown renderer for streamed text. Accepts text chunks
// via write(), buffers by line internally, and emits ANSI-formatted
// output to stdout. Handles bold **, italic *, inline code `,
// fenced code blocks ```lang, headings #/##/###, and bullet/numbered
// lists. Nested inline formatting is not supported (scope: 80% case).
//
// Falls back to raw passthrough when color is disabled.
//
// Optionally holds a non-owning Spinner pointer: on the first byte of
// real output, the spinner is stopped so the user sees the thinking
// indicator up until something is actually visible.
enum class TableAlign { Left, Right, Center };

class MarkdownRenderer {
public:
	MarkdownRenderer();
	void SetSpinner(Spinner* s) { fSpinner = s; }
	// Optional prefix emitted immediately before the first streamed
	// character (after the spinner clears itself). Used to print the
	// "claude> " label at the exact moment output begins, so the
	// spinner does not overwrite it.
	void SetResponsePrefix(const std::string& prefix) { fResponsePrefix = prefix; }
	void Write(const std::string& chunk);
	void Flush();
private:
	void Emit(const std::string& s);
	// Emit the response prefix (e.g. "claude> ") and stop the spinner
	// exactly once, regardless of whether any text ever arrived.
	// Idempotent: no-op after the first call.  Called at the top of
	// both Write() and Flush() so the label always appears even when
	// the model's response contains no text (tool-only turns).
	void FlushPrefix();
	void RenderLine(const std::string& line);
	void RenderInline(const std::string& text);
	std::string RenderInlineToString(const std::string& text);

	// Markdown table buffering. Tables span multiple lines and
	// need per-column width computation, so we accumulate rows
	// here and emit the aligned output on the first non-table
	// line (or on flush()).
	void FlushTable();

	std::string fLineBuffer;
	std::string fCodeBlockLang;
	std::string fDiffLang;          // lang hint for ```diff blocks (empty = plain)
	std::string fResponsePrefix;
	bool        fInCodeBlock     = false;
	bool        fInDiffBlock     = false; // true while inside a ```diff fence
	bool        fFirstOutputDone = false;
	Spinner*    fSpinner           = nullptr;

	std::vector<std::vector<std::string>> fTableRows;
	std::vector<TableAlign>               fTableAligns;
	bool                                  fTableActive = false;
};

// Animated "thinking..." indicator. Spawns a background thread that
// writes dimmed spinner frames to stdout until Stop() (or destruction).
// No-op when color is disabled or stdout is not a TTY.
class Spinner {
public:
	explicit Spinner(std::string label);
	~Spinner();
	Spinner(const Spinner&) = delete;
	Spinner& operator=(const Spinner&) = delete;
	void Stop();

	// Optional non-owning pointer to a live input-token counter that
	// the spinner reads on each frame. When the counter is > 0, the
	// spinner appends `↑ <N> tokens` to its rendered line, matching
	// Claude Code's `(44s · ↑ 652 tokens)` style. Pointer must remain
	// valid for the spinner's lifetime. Safe to leave null.
	void SetLiveInputTokens(const std::atomic<int>* p) {
		fLiveInputTokens = p;
	}
private:
	void Run();
	std::string                   fLabel;
	std::atomic<bool>             fStopping{false};
	std::mutex                    fMutex;
	std::condition_variable       fCv;
	std::thread                   fThread;
	bool                          fActive = false;
	const std::atomic<int>*       fLiveInputTokens = nullptr;
};

} // namespace tui

#endif
