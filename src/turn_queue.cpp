#include "turn_queue.h"

#include <deque>

#include "draft_editor.h"
#include <mutex>
#include <string>

namespace turn_queue {

namespace {

std::mutex              g_mutex;
draft_editor::Draft     g_editor;
// A FIFO, not a single slot: while a turn runs the user may line up
// several follow-ups, and dropping all but the last would silently
// lose work they typed deliberately.
std::deque<std::string> g_queued;
bool                    g_open = false;

// Longest draft worth holding. A stuck key or a pasted file during a
// turn should not grow this without bound.
constexpr std::size_t kMaxDraft = 4096;

// Bound the queue too: a user who keeps typing while a long turn runs
// should not be able to line up an unbounded backlog.
constexpr std::size_t kMaxQueued = 16;

} // namespace

void Begin()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_open = true;
	// Neither the queue nor an unfinished draft is cleared. A draft is
	// only still here when a queued message started this turn without
	// the prompt going back to libedit in between (see turn_queue.h).
}

void End()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_open = false;
	// The text stays for TakeDraft() or the next Begin(). Only a
	// half-received escape sequence is dropped: nothing will feed its
	// remaining bytes now.
	g_editor.ResetEscape();
}

Action Feed(char byte)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_open) return Action::kIgnored;

	switch (g_editor.Feed(byte)) {
		case draft_editor::Event::kSubmit: {
			if (g_editor.Empty()) return Action::kIgnored;
			if (g_queued.size() >= kMaxQueued) return Action::kIgnored;
			g_queued.push_back(g_editor.Text());
			g_editor.Clear();
			return Action::kQueued;
		}
		case draft_editor::Event::kCancel:
			g_editor.Clear();
			return Action::kBuffered;
		case draft_editor::Event::kChanged:
			// Bound the draft so a stuck key or a paste cannot grow it
			// without limit.
			if (g_editor.Text().size() > kMaxDraft) g_editor.Clear();
			return Action::kBuffered;
		case draft_editor::Event::kNone:
			// Mid escape sequence: consumed, nothing to redraw.
			return Action::kIgnored;
		case draft_editor::Event::kPassThrough:
		default:
			return Action::kIgnored;
	}
}

std::size_t DraftCursor()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_editor.CursorByte();
}

bool TakeDraft(std::string& out)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_editor.Empty()) return false;
	out = g_editor.Text();
	g_editor.Clear();
	return true;
}

bool Active()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_open;
}

std::string Draft()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_editor.Text();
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
