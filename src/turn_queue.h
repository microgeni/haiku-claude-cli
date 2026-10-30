#ifndef HAIKU_CLAUDE_CLI_TURN_QUEUE_H
#define HAIKU_CLAUDE_CLI_TURN_QUEUE_H

#include <cstddef>
#include <string>

// turn_queue — what the user typed while a turn was still running.
//
// The REPL is synchronous: run_turn() blocks until the model and its
// tools are finished, so anything typed during that window would
// normally be discarded by repl::DrainStaleInput() on the way back to
// the prompt. That is the right default for stray keystrokes, but it
// also throws away a deliberate "here is the next thing to do" typed
// while watching a long turn.
//
// EscInterruptGuard already runs a background thread reading the real
// tty in raw mode during a turn, to catch Esc and Ctrl+X. This module
// is the small amount of shared state that lets the same thread also
// collect a draft: the guard feeds bytes in, and the REPL loop takes
// the finished draft out once the turn returns.
//
// Thread-safe by construction — the guard thread writes and the main
// thread reads, with no other synchronisation between them.
namespace turn_queue {

// What a byte fed to the collector did.
enum class Action {
	kIgnored,   // not interesting (control byte, nothing buffered to erase)
	kBuffered,  // appended to, or erased from, the draft
	kQueued,    // Tab: the draft is complete and ready to collect
};

// Open the collector for a turn, discarding any previous draft.
// Called when a turn starts.
void Begin();

// Close the collector. Bytes fed after this are ignored. Any draft
// that was never completed with Tab is dropped: a half-typed line is
// not a message the user asked to send.
void End();

// Feed one byte read from the tty during a turn.
//
// Printable bytes extend the draft; Backspace and DEL erase; Tab
// completes it. Everything else — including Esc and Ctrl+X, which the
// guard handles itself — is ignored, so this can be called for every
// byte the guard sees.
Action Feed(char byte);

// Whether a turn is open for collecting, i.e. whether the live draft
// owns the input row. False between turns, when libedit owns it.
bool Active();

// The draft so far. Empty when nothing has been typed.
std::string Draft();

// Byte offset of the cursor within Draft(), for drawing it when the
// live prompt is repainted.
std::size_t DraftCursor();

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
