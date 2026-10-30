#include "turn_queue.h"

#include <deque>
#include <mutex>
#include <string>

namespace turn_queue {

namespace {

std::mutex              g_mutex;
std::string             g_draft;
// A FIFO, not a single slot: while a turn runs the user may line up
// several follow-ups, and dropping all but the last would silently
// lose work they typed deliberately.
std::deque<std::string> g_queued;
bool                    g_open = false;

// Longest draft worth holding. A stuck key or a pasted file during a
// turn should not grow this without bound.
constexpr std::size_t kMaxDraft = 4096;

} // namespace

void Begin()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_draft.clear();
	g_open = true;
	// A draft completed during the previous turn but never collected is
	// kept: the REPL collects between turns, so the only way to see one
	// here is an auto-compact or similar running a turn of its own.
}

void End()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_open = false;
	// An unfinished draft is deliberately dropped — the user never
	// pressed Tab, so they never asked for it to be sent.
	g_draft.clear();
}

Action Feed(char byte)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_open) return Action::kIgnored;

	const auto c = static_cast<unsigned char>(byte);

	// Tab completes the draft.
	if (c == '\t') {
		if (g_draft.empty()) return Action::kIgnored;
		g_queued.push_back(g_draft);
		g_draft.clear();
		return Action::kQueued;
	}

	// Backspace / DEL erase one character. Erasing back to empty is
	// still a buffered action, so the caller knows the display changed.
	if (c == 0x08 || c == 0x7f) {
		if (g_draft.empty()) return Action::kIgnored;
		// Drop any UTF-8 continuation bytes first, then the lead byte,
		// so a multi-byte character is erased whole. Popping the
		// continuations alone leaves the lead byte behind and the draft
		// malformed.
		while (!g_draft.empty()
		       && (static_cast<unsigned char>(g_draft.back()) & 0xC0) == 0x80)
			g_draft.pop_back();
		if (!g_draft.empty()) g_draft.pop_back();
		return Action::kBuffered;
	}

	// Printable ASCII and any UTF-8 lead/continuation byte extend it.
	// Control bytes (Esc, Ctrl+X, CR, LF) are left to the guard.
	if (c >= 0x20 && c != 0x7f) {
		if (g_draft.size() >= kMaxDraft) return Action::kIgnored;
		g_draft.push_back(byte);
		return Action::kBuffered;
	}
	return Action::kIgnored;
}

std::string Draft()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_draft;
}

void Enqueue(const std::string& text)
{
	if (text.empty()) return;
	std::lock_guard<std::mutex> lock(g_mutex);
	g_queued.push_back(text);
}

bool TakeQueued(std::string& out)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_queued.empty()) return false;
	out = g_queued.front();
	g_queued.pop_front();
	return true;
}

bool HasQueued()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return !g_queued.empty();
}

std::size_t QueuedCount()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_queued.size();
}

} // namespace turn_queue
