#ifndef HAIKU_CLAUDE_CLI_REPORTS_WINDOW_H
#define HAIKU_CLAUDE_CLI_REPORTS_WINDOW_H

#include <string>
#include <vector>

#include <ColumnListView.h>
#include <Messenger.h>
#include <TextView.h>
#include <Window.h>

#include "gui_widgets.h"   // TextFindBar
#include "reports.h"

class BButton;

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
//
// The list is a COLUMN list (BColumnListView): unread mark, title,
// author, date — each its own column, so clicking a header sorts by it
// (the date column sorts by the real time_t, not its spelling), and a
// later filter row has columns to filter on. The old single-column list
// drew all of this into one string, which could be read but not asked
// anything.
namespace reports_ui {

// One row of the list, carrying its report. Fields: dot, title, author,
// date. The class exists so a selection can hand back the whole report
// rather than re-deriving it from field text.
class ReportRow : public BRow {
public:
	explicit ReportRow(const reports::Report& report);

	const reports::Report& Report() const { return fReport; }

	// Mark read in the row itself: clears the dot. The caller writes the
	// attribute; this is the redraw half.
	void MarkRead();

private:
	reports::Report fReport;
};

class ReportList;   // BColumnListView subclass, in the .cpp

// The content and behaviour, hosted either by ReportsWindow or, by
// default, as a tab in ChatWindow — the same split as the board and the
// feed, and for the same reasons.
class ReportsView : public BView {
public:
	explicit ReportsView(const BMessenger& target);

	// The buttons' target needs a BMessenger to this view, which is only
	// valid once the view belongs to a looper.
	void AttachedToWindow() override;

	// Replace the list from .claude/reports. Selection survives by path;
	// otherwise the newest report is shown (but not marked read — the
	// user has not clicked it).
	void SetReports(const std::vector<reports::Report>& list);

	void SetProjectName(const std::string& name);

	const std::string& Title() const { return fTitle; }
	const std::string& TabLabel() const { return fTabLabel; }

	void MessageReceived(BMessage* msg) override;

	// Called by the list on every selection change (the column list's
	// own virtual, not a message — no messenger guesswork).
	void SelectionChanged();

	// Cmd +/− while this view is in front, the chat's steps exactly
	// (5% per step, 60%–250%, 0 = reset). Scales the RENDERED report;
	// the list deliberately stays at its size — it is navigation, and a
	// messenger does not zoom its contact list.
	void Zoom(int delta);
	// The factor itself, for persisting across launches; SetZoomFactor
	// clamps and re-renders, so a restored value behaves like a zoomed one.
	float ZoomFactor() const { return fZoom; }
	void  SetZoomFactor(float factor);

private:
	void _ShowDetail(ReportRow* row);
	// The selected row, or null.
	ReportRow* _Selected() const;
	// Every unread report marked read in one pass; the window told once.
	void _MarkAllRead();
	void _UpdateTitle();

	BMessenger  fTarget;
	ReportList* fList   = nullptr;
	BTextView*  fDetail = nullptr;
	TextFindBar* fFindBar = nullptr;
	BButton*    fReadAllBtn = nullptr;
	std::string fProjectName;
	std::string fSelectedPath;
	float       fZoom = 1.0f;
	std::string fTitle;
	std::string fTabLabel;
	int         fUnread = 0;
};

// A window with nothing in it but a ReportsView, for reading beside a
// conversation. Hides on close; ChatWindow::QuitRequested quits it.
class ReportsWindow : public BWindow {
public:
	ReportsWindow(BRect frame, const BMessenger& target);

	void SetReports(const std::vector<reports::Report>& list);
	void SetProjectName(const std::string& name);
	void SetZoomFactor(float factor);

	void MessageReceived(BMessage* msg) override;
	bool QuitRequested() override;

private:
	BMessenger   fTarget;
	ReportsView* fReports = nullptr;   // owned by the view hierarchy
};

} // namespace reports_ui

#endif // HAIKU_CLAUDE_CLI_REPORTS_WINDOW_H
