#ifndef HAIKU_CLAUDE_CLI_DRAFT_EDITOR_H
#define HAIKU_CLAUDE_CLI_DRAFT_EDITOR_H

#include <cstddef>
#include <string>

// draft_editor — a minimal line editor for the prompt that stays live
// while a turn runs.
//
// libedit cannot be used for this. It owns the terminal only between
// turns, and making it run concurrently with streamed output is what
// defeated an earlier attempt at a live prompt (commit e502699,
// "multiline edit glitches ... racing with libedit while the user
// typed"). So during a turn the draft is edited by this instead:
// around 200 lines that we control completely, painted only from the
// serialised output path.
//
// What that buys: a visible, editable prompt mid-turn. What it costs:
// no history recall and no tab completion until the turn ends and
// libedit takes over again. Those are worth giving up — a follow-up is
// usually typed, not recalled — but it is a real difference and not an
// oversight.
//
// Pure state. It is fed bytes and asked what it now looks like; it
// never touches a terminal. That is what makes it unit-testable,
// including the escape-sequence handling that would otherwise only be
// exercisable by hand.
namespace draft_editor {

// What feeding a byte did.
enum class Event {
	kNone,      // consumed, nothing to redraw (mid escape sequence)
	kChanged,   // the text or cursor moved; repaint
	kSubmit,    // Enter or Tab: the draft is ready to queue
	kCancel,    // Ctrl+C / Ctrl+U on an empty draft: abandon it
	kPassThrough, // not ours to handle; the caller should act on it
};

class Draft {
public:
	// Feed one byte read from the tty. Bytes may arrive split across
	// reads, so escape sequences are assembled across calls.
	Event Feed(char byte);

	// The text as typed.
	const std::string& Text() const { return fText; }

	// Byte offset of the cursor within Text().
	std::size_t CursorByte() const { return fCursor; }

	// Display columns before the cursor, which is what a terminal needs
	// to place it. Differs from CursorByte() for non-ASCII.
	std::size_t CursorCols() const;

	bool Empty() const { return fText.empty(); }

	// Drop the text and reset the cursor and any partial escape state.
	void Clear();

	// Forget a half-received escape sequence but keep the text. For a
	// draft that outlives the reader feeding it: the rest of the
	// sequence is never coming, and without this the next byte fed
	// would be swallowed as its continuation.
	void ResetEscape();

	// The byte that was not ours, valid after kPassThrough.
	char PassedThrough() const { return fPassThrough; }

private:
	// Move the cursor one character (not byte) in either direction.
	void MoveLeft();
	void MoveRight();
	// Erase the character before / at the cursor.
	void EraseBack();
	void EraseForward();
	// Erase the word before the cursor.
	void EraseWordBack();

	std::string fText;
	std::size_t fCursor = 0;

	// Escape-sequence assembly. kNone until an ESC arrives.
	enum class EscState { kNone, kEsc, kCsi };
	EscState    fEsc = EscState::kNone;
	std::string fCsi;          // parameter bytes collected so far
	char        fPassThrough = 0;
};

} // namespace draft_editor

#endif // HAIKU_CLAUDE_CLI_DRAFT_EDITOR_H
