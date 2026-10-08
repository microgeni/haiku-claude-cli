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
class BButton;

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

// The feed's content and behaviour. Hosted either by ActivityWindow or,
// by default, as a tab in ChatWindow — the same split as the board, and
// for the same reasons (see board_window.h).
class ActivityView : public BView {
public:
	explicit ActivityView(const BMessenger& target);

	// The list's target needs a BMessenger to this view, which is only
	// valid once the view belongs to a looper.
	void AttachedToWindow() override;

	// The people whose faces the rows draw. Set before SetTasks.
	void SetRoster(const std::vector<board_ui::Person>& roster);

	// Rebuild the feed from the board. Reads each task's body from disk,
	// which List() does not fill.
	void SetTasks(const std::vector<board::Task>& tasks);

	void SetProjectName(const std::string& name);

	// "Activity: project  (3)", carrying the unread count the way a chat
	// client's title does. The window uses it as its title; a tab uses it
	// as its label, which is why the view computes it rather than setting
	// a title it may not have.
	const std::string& Title() const { return fTitle; }
	// The label for a TAB: "Activity (4)", without the project name — a
	// tab is already inside that project's window.
	const std::string& TabLabel() const { return fTabLabel; }

	void MessageReceived(BMessage* msg) override;

private:
	void _ShowDetail(EventItem* item);
	void _UpdateTitle();
	const board_ui::Person* _PersonNamed(const std::string& name) const;
	// Put the newest row at the bottom of the viewport. Safe to call
	// before the list has been laid out — it simply does nothing then,
	// which is why SetTasks also posts a deferred one.
	void _ScrollToLatest();
	// Whether the viewport is already at the end, so a rebuild should
	// follow the news rather than yank the reader away from an older
	// message they had scrolled back to.
	bool _IsNearBottom() const;

	BMessenger  fTarget;
	BListView*  fList   = nullptr;
	BTextView*  fDetail = nullptr;
	BButton*    fJumpBtn = nullptr;
	std::vector<board_ui::Person> fRoster;
	std::string fProjectName;
	std::string fTitle;
	std::string fTabLabel;
	int         fUnread = 0;
	// False until the first SetTasks has put rows in. The first fill
	// always jumps to the newest message; later ones only do when the
	// reader was already there.
	bool        fPopulated = false;
};

// A window with nothing in it but an ActivityView, for watching the feed
// beside a conversation rather than instead of one.
class ActivityWindow : public BWindow {
public:
	ActivityWindow(BRect frame, const BMessenger& target);

	// Forwarded to the inner view, so existing callers are unaffected.
	void SetRoster(const std::vector<board_ui::Person>& roster);
	void SetTasks(const std::vector<board::Task>& tasks);
	void SetProjectName(const std::string& name);

	void MessageReceived(BMessage* msg) override;

	// Hide rather than quit, like the board, so the window toggles back
	// with its state intact. ChatWindow::QuitRequested must Quit() it.
	bool QuitRequested() override;

private:
	BMessenger    fTarget;
	ActivityView* fFeed = nullptr;   // owned by the view hierarchy
};

} // namespace activity_ui

#endif // HAIKU_CLAUDE_CLI_ACTIVITY_WINDOW_H
