#ifndef HAIKU_CLAUDE_CLI_TURN_QUEUE_H
#define HAIKU_CLAUDE_CLI_TURN_QUEUE_H

#include <cstddef>
#include <string>

// turn_queue — what the user typed while a turn was still running.
//
// The REPL is synchronous: run_turn() blocks until the model and its
// tools are finished, and libedit does not run during that window. So
// that the prompt stays usable anyway, this module holds a draft that
// is edited while the turn runs (see draft_editor.h) and a FIFO of the
// messages completed with Enter or Tab.
//
// EscInterruptGuard already runs a background thread reading the real
// tty in raw mode during a turn, to catch Esc and Ctrl+X. This module
// is the small amount of shared state that lets the same thread also
// collect a draft: the guard feeds bytes in, and the REPL loop takes
// queued messages, and whatever draft is left, out once the turn
// returns.
//
// Thread-safe by construction — the guard thread writes and the main
// thread reads, with no other synchronisation between them.
namespace turn_queue {

// What a byte fed to the collector did.
enum class Action {
	kIgnored,   // not interesting (control byte, nothing buffered to erase)
	kBuffered,  // appended to, or erased from, the draft
	kQueued,    // Enter or Tab: the draft is complete and ready to collect
};

// Open the collector. Called when a turn starts.
//
// A draft left over from the previous turn is kept, not cleared: when
// a queued message starts the next turn straight away the prompt never
// goes back to libedit, and what the user was in the middle of typing
// has to still be on the row.
void Begin();

// Close the collector. Bytes fed after this are ignored.
//
// An unfinished draft is never *sent* — the user did not press Enter —
// but it is not discarded either. It stays here until the next turn
// opens the collector again or the REPL takes it with TakeDraft() to
// seed the prompt. Dropping it lost whatever was being typed at the
// moment a turn happened to finish.
void End();

// Feed one byte read from the tty during a turn.
//
// Printable bytes extend the draft, the editing keys draft_editor
// understands edit it, and Enter or Tab completes it. Everything else
// — including Esc and Ctrl+X, which the guard handles itself — is
// ignored, so this can be called for every byte the guard sees.
Action Feed(char byte);

// Whether a turn is open for collecting, i.e. whether the live draft
// owns the input row. False between turns, when libedit owns it.
bool Active();

// The draft so far. Empty when nothing has been typed.
std::string Draft();

// Byte offset of the cursor within Draft(), for drawing it when the
// live prompt is repainted.
std::size_t DraftCursor();

// Move the unfinished draft out, leaving none behind. Returns false,
// and leaves `out` alone, when there is nothing typed. The REPL calls
// this when the prompt goes back to libedit, so the text carries over
// into the line being edited there.
bool TakeDraft(std::string& out);

// Queue `text` directly, without going through Feed(). Used once the
// prompt is live during a turn and a whole line arrives at once.
void Enqueue(const std::string& text);

// Take the oldest queued message. Returns false and leaves `out` alone
// when the queue is empty. Collecting consumes it, so the REPL drains
// the queue one turn at a time and order is preserved.
bool TakeQueued(std::string& out);

// Whether anything is queued, without consuming it.
bool HasQueued();

// How many messages are waiting, for the status row's "2 queued".
std::size_t QueuedCount();

} // namespace turn_queue

#endif // HAIKU_CLAUDE_CLI_TURN_QUEUE_H
