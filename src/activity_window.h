#ifndef HAIKU_CLAUDE_CLI_ACTIVITY_WINDOW_H
#define HAIKU_CLAUDE_CLI_ACTIVITY_WINDOW_H

#include <map>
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

// One row. Draws the sender's face, a chat bubble with the message, and
// the time. The face is BORROWED from ActivityView's per-person cache —
// decoding it per row is what made opening the feed take seconds.
class EventItem : public BListItem {
public:
	EventItem(const FeedEvent& event, const board_ui::Person* sender,
	          BBitmap* face);

	void DrawItem(BView* owner, BRect frame, bool complete) override;
	void Update(BView* owner, const BFont* font) override;

	const FeedEvent& Event() const { return fEvent; }

	// Mark read in the item itself. The caller writes the attribute; this
	// is the redraw half, so a click does not need a full rebuild.
	void MarkRead() { fEvent.read = true; }

private:
	// Word-wrap the body for the bubble, capped so one long reply cannot
	// eat the feed. Cached per item; recomputed by Update, which runs
	// when the item is added — the feed rebuilds on every board change,
	// so a resized list is never stale for long.
	void _WrapBody(const BFont* font, float maxWidth);

	FeedEvent fEvent;
	BBitmap*           fFace = nullptr;   // borrowed from the view's cache
	rgb_color          fColor = { 128, 128, 128, 255 };
	std::vector<std::string> fLines;      // wrapped body, capped
	float              fTextWidth = 0.0f; // widest wrapped line, px
	bool               fMine = false;     // the user's own message
};

// The feed's content and behaviour. Hosted either by ActivityWindow or,
// by default, as a tab in ChatWindow — the same split as the board, and
// for the same reasons (see board_window.h).
class ActivityView : public BView {
public:
	explicit ActivityView(const BMessenger& target);
	~ActivityView() override;

	// The list's target needs a BMessenger to this view, which is only
	// valid once the view belongs to a looper.
	void AttachedToWindow() override;

	// Called by the list (FeedList in the .cpp) whenever ITS frame
	// changes. The feed is filled before the layout pass sizes the list
	// — the tab is created, fed, then selected — so bubbles are wrapped
	// for a stale width and the scroll offset is computed against row
	// heights that are about to change: the view opened parked in the
	// blank space past the last message. The parent view's FrameResized
	// and a self-posted message both run BEFORE the layout pass lays the
	// child out, which is why this must hang off the list's own resize —
	// the one moment its geometry is known to be final. It also fires
	// when the list/detail splitter moves, which no parent hook sees.
	void ListGeometryChanged();

	// Called by the list after every scroll, wherever it came from.
	// Keeps two things truthful that used to go stale: fFollowTail — so
	// scrolling back to read means a later resize or refresh leaves you
	// there, and scrolling to the end means the feed follows the news
	// again — and the jump button, which now lights the moment the
	// newest message is out of view rather than only when a new one
	// arrived while you were away. That is how a chat client's
	// jump-to-latest behaves.
	void ScrollPositionChanged();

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
	// The button: every unread message marked read in one pass, the
	// window told once at the end.
	void _MarkAllRead();
	void _UpdateTitle();
	const board_ui::Person* _PersonNamed(const std::string& name) const;
	// Put the newest row at the bottom of the viewport. Computed from the
	// rows' real frames and clamped, so it can position exactly at the
	// last message or not move at all — never beyond the content.
	void _ScrollToLatest();
	// Recompute every bubble's wrap for the list's current width.
	void _RewrapRows();
	// Whether the viewport is already at the end, so a rebuild should
	// follow the news rather than yank the reader away from an older
	// message they had scrolled back to.
	bool _IsNearBottom() const;

	BMessenger  fTarget;
	BListView*  fList   = nullptr;

	// ── Why opening the feed used to take seconds ────────────────────────
	// Every rebuild re-read every card's body and decoded the sender's
	// picture once PER MESSAGE, all on the window thread. Both are
	// memoised now, so a rebuild costs disk only for cards that changed
	// and a decode only for people not seen before.

	// Face per person, decoded once and borrowed by every row that
	// person sent. Presence in the map means "tried"; the value may be
	// null (no picture — rows draw initials). Cleared by SetRoster: a
	// changed picture or colour arrives as a roster refresh, and every
	// call site follows SetRoster with SetTasks, which rebuilds the rows
	// that borrow from it. SetRoster also empties the list itself, so no
	// row can dangle even if a future caller forgets the second half.
	BBitmap* _FaceFor(const board_ui::Person* person);
	std::map<std::string, BBitmap*> fFaceCache;

	// Card bodies by path, valid while claude:modified is unchanged.
	// Sound because every body change bumps it — SetDone/SetFailed close
	// the body and then SetStatus stamps the time — while SetRead, the
	// one write a feed click makes, deliberately leaves it alone (it
	// would reorder the board otherwise). Attributes are NOT cached:
	// List() delivers those fresh, read flags included.
	struct CachedBody {
		time_t      modified = 0;
		std::string request;
		std::string result;
	};
	std::map<std::string, CachedBody> fBodyCache;

	BTextView*  fDetail = nullptr;
	BButton*    fJumpBtn = nullptr;
	BButton*    fReadAllBtn = nullptr;
	BButton*    fClearOldBtn = nullptr;
	std::vector<board_ui::Person> fRoster;
	std::string fProjectName;
	std::string fTitle;
	std::string fTabLabel;
	int         fUnread = 0;
	// False until the first SetTasks has put rows in. The first fill
	// always jumps to the newest message; later ones only do when the
	// reader was already there.
	bool        fPopulated = false;
	// Whether the view is "at the tail": newest message kept in view
	// across fills and layout changes. True until the reader scrolls
	// back; a fill that finds them back there leaves them alone.
	bool        fFollowTail = true;
	// The list width the bubbles were last wrapped for; a resize to a
	// different width re-wraps them.
	float       fWrapWidth = -1.0f;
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
