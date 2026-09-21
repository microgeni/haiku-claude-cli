#ifndef HAIKU_CLAUDE_CLI_ACTIVITY_WINDOW_H
#define HAIKU_CLAUDE_CLI_ACTIVITY_WINDOW_H

#include <string>
#include <vector>

#include <GraphicsDefs.h>
#include <ListView.h>
#include <Messenger.h>
#include <TextView.h>
#include <Window.h>

#include "board.h"
#include "board_window.h"   // board_ui::Person — the same roster the cards use

class BBitmap;

// The activity feed: everything that has passed between team members,
// oldest first.
//
// A feed, not a group chat, and named that way on purpose. Delegation is
// fire-and-forget — Ask posts a task and returns immediately, and the
// assignee's reply becomes the task's Done note — so the only traffic
// that ever crosses between two people is the request and the reply. An
// agent's working conversation stays in its own session. What this shows
// is therefore handoffs: two messages per task, no chatter between them.
//
// It reads the board rather than a log of its own. Every message is
// already on disk, attributed and timestamped, so a second store would
// only be a second thing to keep in sync — and one that could disagree.
// The cost is that deleting a card also deletes that exchange from the
// history: the board is the record.
namespace activity_ui {

// One message: the request a task opened with, or the reply it closed
// with.
struct FeedEvent {
	std::string taskPath;
	std::string from;        // who wrote it ("" = the user)
	std::string to;          // who it was for ("" = anyone)
	std::string title;       // the task it belongs to, for context
	std::string body;        // request, or Done note
	time_t      when    = 0;
	bool        isReply = false;
	bool        read    = false;   // claude:read_request / claude:read_reply
};

// One row. Draws the sender's face, "From → To", the time, and the
// first line of the body; the full text goes to the detail pane.
class EventItem : public BListItem {
public:
	EventItem(const FeedEvent& event, const board_ui::Person* sender);
	~EventItem() override;

	void DrawItem(BView* owner, BRect frame, bool complete) override;
	void Update(BView* owner, const BFont* font) override;

	const FeedEvent& Event() const { return fEvent; }

	// Mark read in the item itself. The caller writes the attribute; this
	// is the redraw half, so a click does not need a full rebuild.
	void MarkRead() { fEvent.read = true; }

private:
	FeedEvent fEvent;
	BBitmap*           fFace = nullptr;   // owned; null = draw initials
	rgb_color          fColor = { 128, 128, 128, 255 };
};

class ActivityWindow : public BWindow {
public:
	ActivityWindow(BRect frame, const BMessenger& target);

	// The people whose faces the rows draw. Set before SetTasks.
	void SetRoster(const std::vector<board_ui::Person>& roster);

	// Rebuild the feed from the board. Reads each task's body from disk,
	// which List() does not fill.
	void SetTasks(const std::vector<board::Task>& tasks);

	void SetProjectName(const std::string& name);

	void MessageReceived(BMessage* msg) override;

	// Hide rather than quit, like the board, so the window toggles back
	// with its state intact. ChatWindow::QuitRequested must Quit() it.
	bool QuitRequested() override;

private:
	void _ShowDetail(EventItem* item);
	// Title carries the unread count, the way a chat client's does.
	void _UpdateTitle();
	const board_ui::Person* _PersonNamed(const std::string& name) const;

	BMessenger  fTarget;
	BListView*  fList   = nullptr;
	BTextView*  fDetail = nullptr;
	std::vector<board_ui::Person> fRoster;
	std::string fProjectName;
	int         fUnread = 0;
};

} // namespace activity_ui

#endif // HAIKU_CLAUDE_CLI_ACTIVITY_WINDOW_H
