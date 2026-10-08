#ifndef HAIKU_CLAUDE_CLI_REPORTS_WINDOW_H
#define HAIKU_CLAUDE_CLI_REPORTS_WINDOW_H

#include <string>
#include <vector>

#include <ListView.h>
#include <Messenger.h>
#include <TextView.h>
#include <Window.h>

#include "reports.h"

// The Reports view: what the team has written down, newest first.
//
// A reader, not a workspace. The board is where work is tracked and the
// feed is where handoffs are watched; this is where a role's periodic
// written account is read after the fact, without replaying the
// conversation that produced it. Nothing here starts, assigns or closes
// anything — the only state it writes is "read".
//
// It reads the .claude/reports directory rather than keeping a store of
// its own, for the reason the feed reads the board: the files are already
// on disk with their attributes, and a second copy could only disagree
// with the first.
namespace reports_ui {

// One row: an unread dot, the title, and who wrote it and when.
//
// No face, unlike a feed row. A report is a document rather than a
// message between two people, and the author is a line of provenance on
// it rather than the point of it. (If reports later come from many roles
// at once, the avatar is the obvious next thing to add here.)
class ReportItem : public BListItem {
public:
	explicit ReportItem(const reports::Report& report);

	void DrawItem(BView* owner, BRect frame, bool complete) override;
	void Update(BView* owner, const BFont* font) override;

	const reports::Report& Report() const { return fReport; }

	// Mark read in the item itself. The caller writes the attribute; this
	// is the redraw half, so a click does not need a full rebuild.
	void MarkRead() { fReport.read = true; }

private:
	reports::Report fReport;
};

// The content and behaviour, hosted either by ReportsWindow or, by
// default, as a tab in ChatWindow — the same split as the board and the
// feed, and for the same reasons.
class ReportsView : public BView {
public:
	explicit ReportsView(const BMessenger& target);

	// The list's target needs a BMessenger to this view, which is only
	// valid once the view belongs to a looper.
	void AttachedToWindow() override;

	// Replace the contents. The caller has already read the directory.
	void SetReports(const std::vector<reports::Report>& list);
	void SetProjectName(const std::string& name);

	// "Reports: project  (2)", carrying the unread count the way the feed
	// does. Used as the window title, or as the tab's label.
	const std::string& Title() const { return fTitle; }
	// The label for a TAB, which is narrow and already sits inside the
	// project's own window: "Reports (2)", never "Reports: project (2)".
	// Separate from Title() because that is also the standalone window's
	// title, where naming the project does earn its space.
	const std::string& TabLabel() const { return fTabLabel; }

	void MessageReceived(BMessage* msg) override;

	// Cmd +/− while this view is in front, the chat's steps exactly
	// (5% per step, 60%–250%, 0 = reset). Scales the RENDERED report;
	// the list deliberately stays at its size — it is navigation, and a
	// messenger does not zoom its contact list.
	void Zoom(int delta);

private:
	void _ShowDetail(ReportItem* item);
	// The selected row, or null — re-rendering (zoom) needs it without
	// re-deriving selection logic at every call site.
	ReportItem* _Selected() const;
	void _UpdateTitle();

	BMessenger  fTarget;
	BListView*  fList   = nullptr;
	BTextView*  fDetail = nullptr;
	std::string fProjectName;
	std::string fTitle;
	std::string fTabLabel;
	int         fUnread = 0;
	// Kept so a rebuild can restore the selection: the view is refreshed
	// whenever the directory changes, and losing the open report each
	// time an unrelated one is filed would make it unreadable.
	std::string fSelectedPath;
	float       fZoom = 1.0f;
};

// A window with nothing in it but a ReportsView, for keeping the reports
// open beside a conversation rather than instead of one.
class ReportsWindow : public BWindow {
public:
	ReportsWindow(BRect frame, const BMessenger& target);

	void SetReports(const std::vector<reports::Report>& list);
	void SetProjectName(const std::string& name);

	void MessageReceived(BMessage* msg) override;

	// Hide rather than quit, like the board and the feed, so the window
	// toggles back with its state intact. ChatWindow::QuitRequested must
	// Quit() it.
	bool QuitRequested() override;

private:
	BMessenger   fTarget;
	ReportsView* fReports = nullptr;   // owned by the view hierarchy
};

} // namespace reports_ui

#endif // HAIKU_CLAUDE_CLI_REPORTS_WINDOW_H
