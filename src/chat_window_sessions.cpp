// chat_window_sessions.cpp — ChatWindow's project-sidebar methods
// (toggle / refresh / open / delete / rename), split out of chat_window.cpp
// for navigability. These implement ChatWindow:: members declared in
// chat_window.h and share the class's private state like any other method.
//
// The sidebar is a ProjectTreeView docked in fSplit (item 0). It is an
// ordinary child of this window, so — unlike the floating SessionWindow it
// replaced — none of this needs to lock another looper.

#include "chat_window.h"

#include <atomic>
#include <cctype>
#include <dirent.h>
#include <fstream>
#include <algorithm>
#include <set>
#include <thread>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <Alert.h>
#include <Application.h>
#include <Entry.h>
#include <FilePanel.h>
#include <Path.h>
#include <SplitView.h>

#include "agents.h"
#include "api.h"
#include "avatar.h"
#include "avatar_picker.h"
#include "board.h"
#include "config.h"
#include "gui_widgets.h"     // RenameModal
#include "name_gen.h"
#include "board_window.h"
#include "gui_scale.h"
#include "gui_prefs.h"
#include "notify.h"
#include "models.h"
#include "paths.h"
#include "project_tree.h"
#include "role_dialog.h"
#include "session_store.h"
#include "skills.h"
#include "team.h"

// ---------------------------------------------------------------------------
// Sidebar visibility
// ---------------------------------------------------------------------------

// View ▸ Project Sidebar (Cmd-B). Collapses split item 0 rather than hiding
// the view, so the layout stays consistent; the splitter is zeroed while
// collapsed so nothing is left behind on the left edge.
// The mode a window starts in when its prefs are silent: Team when the
// project has people, Simple when it does not.
//
// Data-driven rather than a fixed default so neither kind of user is
// surprised — an existing project with a team keeps working exactly as
// before, and a bare directory opens as a plain chat instead of showing
// a sidebar and four views it has no use for.
bool ChatWindow::_DefaultTeamMode() const
{
	return _ProjectHasTeam();
}


// Whether this project has a team at all.
//
// <project>/.claude/team is the ONLY authority (team.h), and that makes
// it the authority for the mode too: Team mode is the sidebar, the
// people and the four project views, none of which has anything to show
// without it.
bool ChatWindow::_ProjectHasTeam() const
{
	return !team::Load(fProjectDir).empty();
}


// Bring the mode back in line with the project.
//
// The preferences file used to win outright, which meant a window could
// open in Team mode — sidebar, Board, Activity, Reports, Scheduled Jobs
// — for a project with nobody on it: every view empty, every person menu
// blank, and no way to tell whether that was a bug or the truth. The
// project decides now:
//
//   no team   → Simple, always. There is nothing for Team mode to show,
//               so this is not a default but the only honest answer, and
//               a saved preference cannot overrule it.
//   a team    → Team, unless the user has deliberately chosen Simple for
//               this window. Working simply in a project that HAS a team
//               is a reasonable thing to want; claiming a team that does
//               not exist is not.
//
// Called whenever either side may have moved: after preferences are
// applied, when the project directory changes, and on every tree refresh
// — which is also what the team file's node monitor triggers, so a team
// appearing or being deleted outside the app is picked up live.
void ChatWindow::_SyncModeToProject()
{
	if (!fModeSyncArmed) return;

	const bool hasTeam = _ProjectHasTeam();
	if (!hasTeam) {
		// Forced. The explicit-choice flag is cleared with it: a Team
		// choice made for a project that no longer has a team is not a
		// preference to honour later, it is a stale answer to a question
		// that changed.
		if (fTeamMode) {
			fTeamModeChosen = false;
			_SetTeamMode(false);
		}
		return;
	}
	if (!fTeamMode && !fTeamModeChosen)
		_SetTeamMode(true);
}


// Apply the mode to this window.
//
// Simple mode takes the project views OUT of the View and Windows menus
// rather than disabling them: in Simple mode they do not exist, and a row
// that is permanently greyed out is just clutter. The Windows menu, whose
// every row is a view, leaves the bar entirely. Nothing on disk is touched —
// the team file, the board and the schedules all stay — so switching back
// to Team restores everything.
void ChatWindow::_SetTeamMode(bool team)
{
	fTeamMode = team;

	// The team-only entries, in whichever menu each was built in.
	if (!team) {
		for (const auto& entry : fTeamViewItems) {
			if (entry.menu != nullptr && entry.menu->IndexOf(entry.item) >= 0)
				entry.menu->RemoveItem(entry.item);
		}
	} else {
		// Ascending, so each lands at the index it was built at.
		for (const auto& entry : fTeamViewItems) {
			if (entry.menu != nullptr && entry.menu->IndexOf(entry.item) < 0)
				entry.menu->AddItem(entry.item, entry.index);
		}
	}

	// The Windows menu itself stays on the bar in both modes: it holds
	// Docs, which is not a team view, so removing the four team rows
	// above leaves a one-row menu rather than an empty title.

	// The project sidebar. Collapsed and unavailable in Simple mode: the
	// tree is the team, the views and the benches, none of which Simple
	// has.
	if (fSplit != nullptr) {
		const bool collapsed = fSplit->IsItemCollapsed(0);
		if (!team && !collapsed) {
			fSplit->SetItemCollapsed(0, true);
			fSplit->SetSplitterSize(0.0f);
		} else if (team && collapsed) {
			fSplit->SetItemCollapsed(0, false);
			fSplit->SetSplitterSize(fSplitterSize);
			_RefreshSessionList();
		}
	}
	if (fSidebarItem != nullptr) {
		fSidebarItem->SetEnabled(team);
		fSidebarItem->SetMarked(team);
	}

	// Any view tab already open has to go: it is one of the things Simple
	// mode says does not exist, and leaving it in the strip would be the
	// one place the mode did not hold.
	if (!team && fTabView != nullptr) {
		for (int32 i = fTabView->CountTabs() - 1; i >= 0; --i) {
			BView* const content = fTabView->ContentAt(i);
			if (dynamic_cast<board_ui::BoardView*>(content) != nullptr
			    || dynamic_cast<activity_ui::ActivityView*>(content) != nullptr
			    || dynamic_cast<reports_ui::ReportsView*>(content) != nullptr
			    || dynamic_cast<schedule_ui::ScheduleView*>(content) != nullptr)
				fTabView->CloseTabAt(i);
		}
		// And the windowed forms, which are hidden rather than closed.
		if (fBoardWindow != nullptr && fBoardWindow->Lock()) {
			if (!fBoardWindow->IsHidden()) fBoardWindow->Hide();
			fBoardWindow->Unlock();
		}
		if (fActivityWindow != nullptr && fActivityWindow->Lock()) {
			if (!fActivityWindow->IsHidden()) fActivityWindow->Hide();
			fActivityWindow->Unlock();
		}
		if (fReportsWindow != nullptr && fReportsWindow->Lock()) {
			if (!fReportsWindow->IsHidden()) fReportsWindow->Hide();
			fReportsWindow->Unlock();
		}
		if (fScheduleWindow != nullptr && fScheduleWindow->Lock()) {
			if (!fScheduleWindow->IsHidden()) fScheduleWindow->Hide();
			fScheduleWindow->Unlock();
		}
	}

	// Every session in the window, so the team TOOLS follow the mode.
	// Without this the model would still be offered Ask, Assign, Report and
	// Schedule in a Simple window, and would post board cards to a board
	// the user cannot open.
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* const tab = fTabView->TabAt(i);
			if (tab != nullptr && tab->Session() != nullptr)
				tab->Session()->SetTeamMode(team);
		}
	}

	_SaveGuiPrefs();
}


void ChatWindow::_ToggleSessionList()
{
	if (fSplit == nullptr) return;
	const bool show = fSplit->IsItemCollapsed(0);
	fSplit->SetItemCollapsed(0, !show);
	fSplit->SetSplitterSize(show ? fSplitterSize : 0.0f);
	if (fSidebarItem != nullptr) fSidebarItem->SetMarked(show);
	if (show) _RefreshSessionList();
	_SaveGuiPrefs();
}

// ---------------------------------------------------------------------------
// Tree contents
// ---------------------------------------------------------------------------

// Show or hide the board. Created on first use and then hidden rather
// than destroyed, so it toggles back with its selection intact — the
// same lifecycle the session browser uses.
// The board tab's view and its index, or null / -1 when no board tab is
// open. Derived by scanning rather than cached, for the same reason
// FrontTab() is: a tab can be closed, moved or destroyed without this
// window being told, and a stale pointer would be used exactly once.
board_ui::BoardView* ChatWindow::_BoardTab(int32* indexOut) const
{
	if (indexOut != nullptr) *indexOut = -1;
	if (fTabView == nullptr) return nullptr;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		if (board_ui::BoardView* board =
				dynamic_cast<board_ui::BoardView*>(fTabView->ContentAt(i))) {
			if (indexOut != nullptr) *indexOut = i;
			return board;
		}
	}
	return nullptr;
}


// View ▸ Board. The board is a tab now, so the toggle is a three-way: open
// it, bring it forward, or — if it is already the tab you are looking at —
// close it again. Closing rather than merely switching away is what makes
// the shortcut a toggle instead of a one-way trip.
void ChatWindow::_ToggleBoard()
{
	int32 index = -1;
	board_ui::BoardView* const board = _BoardTab(&index);
	if (board != nullptr && index >= 0) {
		if (fTabView->FrontContent() == board)
			fTabView->CloseTabAt(index);
		else
			fTabView->SelectTabAt(index);
		return;
	}
	_ShowBoardTab();
}


// Ensure the board tab exists and is in front.
//
// Separate from the toggle because posting a task must not close the
// board it just landed on. Now that tasks are not in the tree, this is
// also the only feedback that a task was created at all.
void ChatWindow::_ShowBoardTab()
{
	if (fTabView == nullptr) return;

	int32 index = -1;
	if (_BoardTab(&index) == nullptr) {
		board_ui::BoardView* board = new board_ui::BoardView(BMessenger(this));
		board->SetProjectName(paths::Leaf(fProjectDir));
		fTabView->AddTab("Board", board);
		index = fTabView->CountTabs() - 1;
	}
	// Derives every view tab's glyph and label from the view it holds.
	// Called explicitly because _SyncChromeToSession below returns early
	// with a view tab in front (_Session() is null), so it cannot be
	// relied on to run this.
	fTabView->RefreshTabLabels();
	_FeedBoard();
	if (index >= 0) {
		fTabView->SelectTabAt(index);
		fTabView->EnsureSelectedIsDisplayed();
	}
	_SyncChromeToSession();
}


// The board in a window of its own, for watching cards move while a turn
// runs in a conversation tab — which a tab, by definition, cannot do.
void ChatWindow::_ShowBoardInWindow()
{
	if (fBoardWindow == nullptr) {
		BRect frame = Frame();
		frame.OffsetBy(gui::ScalePx(40), gui::ScalePx(40));
		frame.right  = frame.left + gui::ScalePx(900);
		frame.bottom = frame.top  + gui::ScalePx(560);
		fBoardWindow = new board_ui::BoardWindow(frame, BMessenger(this));
		fBoardWindow->SetProjectName(paths::Leaf(fProjectDir));
		_FeedBoard();
		fBoardWindow->Show();
		return;
	}

	_FeedBoard();
	if (fBoardWindow->Lock()) {
		if (fBoardWindow->IsHidden()) fBoardWindow->Show();
		fBoardWindow->Activate(true);
		fBoardWindow->Unlock();
	}
}


// Push the current board into the window, if there is one. Called from
// the same place the tree is rebuilt, so the two never disagree.
// The feed's "Clear old…". Archives — never deletes — finished
// conversations whose Done note is at least a week old, after a confirm
// that states the exact count. The feed IS the board, so the guarantees
// live in board::ArchivableBefore: open, running, blocked and undatable
// cards are never offered, and board::Archive moves files within the
// volume so every attribute survives. A cleared exchange is in
// .claude/board/archive, not gone.
void ChatWindow::_ClearOldActivity()
{
	if (fProjectDir.empty()) return;
	const time_t cutoff = std::time(nullptr) - 7 * 24 * 60 * 60;
	const std::vector<std::string> old =
		board::ArchivableBefore(fProjectDir, cutoff);
	if (old.empty()) {
		BAlert* a = new BAlert("Activity",
			"Nothing to clear: no finished conversation is a week old "
			"yet. Open and running work is never cleared.",
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
		a->Go();
		return;
	}
	const std::string text = "Move "
		+ (old.size() == 1 ? std::string("1 finished conversation")
		                   : std::to_string(old.size())
		                     + " finished conversations")
		+ " older than a week out of the feed?\n\nNothing is deleted: "
		  "they are archived to .claude/board/archive, and open or "
		  "running work is never touched.";
	BAlert* confirm = new BAlert("Clear old activity", text.c_str(),
		"Cancel", "Archive", nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	confirm->SetShortcut(0, B_ESCAPE);
	if (confirm->Go() != 1) return;

	board::Archive(fProjectDir, old);
	// The feed, the board and the unread counts all read what just
	// moved; one refresh pass covers the lot.
	_FeedBoard();
	_RefreshSessionList();
}


void ChatWindow::_FeedBoard(){
	board_ui::BoardView* const boardTab = _BoardTab();
	int32 feedIndex = -1;
	activity_ui::ActivityView* const feedTab = _ActivityTab(&feedIndex);
	if (fBoardWindow == nullptr && fActivityWindow == nullptr
	    && boardTab == nullptr && feedTab == nullptr)
		return;
	const std::vector<board::Task> tasks = board::List(fProjectDir);
	const std::vector<board_ui::Person> roster = _TeamRoster();

	// The tab lives in this window's looper, so it is fed directly — no
	// Lock(), which would deadlock on our own thread.
	if (boardTab != nullptr) {
		boardTab->SetProjectName(paths::Leaf(fProjectDir));
		boardTab->SetRoster(roster);
		boardTab->SetTasks(tasks, fRunningTasks);
	}

	// The feed tab the same way, and its label carries the unread count —
	// the window puts that in its title, and a tab's label is the nearest
	// thing it has to one. RefreshTabLabels only relabels conversations,
	// so nothing overwrites this.
	if (feedTab != nullptr) {
		feedTab->SetProjectName(paths::Leaf(fProjectDir));
		feedTab->SetRoster(roster);
		feedTab->SetTasks(tasks);
		if (feedIndex >= 0)
			fTabView->SetTabLabelAt(feedIndex, feedTab->TabLabel().c_str());
	}

	if (fBoardWindow != nullptr && fBoardWindow->Lock()) {
		fBoardWindow->SetProjectName(paths::Leaf(fProjectDir));
		fBoardWindow->SetRoster(roster);
		fBoardWindow->SetTasks(tasks, fRunningTasks);
		fBoardWindow->Unlock();
	}

	// The feed is fed from the same place for the same reason: it reads
	// the board, so anything that changes the board changes it too.
	if (fActivityWindow != nullptr && fActivityWindow->Lock()) {
		fActivityWindow->SetProjectName(paths::Leaf(fProjectDir));
		fActivityWindow->SetRoster(roster);
		fActivityWindow->SetTasks(tasks);
		fActivityWindow->Unlock();
	}
}


// Recount unread board messages per person and push the result at the
// two surfaces that draw it.
//
// Separate from _RefreshSessionList so that reading a message costs a
// recount and two in-place repaints, rather than a full rebuild of the
// tree, the board and the feed the user is clicking in.
//
// Counted from the sender's side, the way a chat client's contact list
// does it: a person is bold because THEY said something unread.
void ChatWindow::_RefreshUnreadCounts()
{
	std::map<std::string, int> unread;
	// board::List() already carries every field this needs. It used to
	// follow up with board::Read() per task, which Slurp()s the whole file
	// — N full file reads on the window thread, on every refresh, purely
	// to test whether the result note was empty. `completed` answers that
	// without the read: SetDone is the only writer of the note and the
	// only writer of that timestamp, so a non-zero one means there is a
	// reply to read.
	for (const board::Task& task : board::List(fProjectDir)) {
		if (!task.readRequest && !task.from.empty())
			++unread[task.from];
		if (task.completed != 0 && !task.readReply && !task.assignee.empty())
			++unread[task.assignee];
	}
	fUnreadByPerson = std::move(unread);
	if (fTree != nullptr)    fTree->SetUnreadByPerson(fUnreadByPerson);
	if (fTabView != nullptr) fTabView->SetUnreadByPerson(fUnreadByPerson);
}


// The team as the board and the feed need it: everyone with a person
// name, the file their face is stored on, and their role's colour.
//
// Built on demand rather than passed in, because _FeedBoard is
// also called straight from _ShowBoardTab, where no tree rebuild has
// just happened.
std::vector<board_ui::Person> ChatWindow::_TeamRoster() const
{
	// The team file is the only source (team.h); no file, no team.
	std::vector<board_ui::Person> roster;
	for (const team::Member& s : team::Load(fProjectDir)) {
		board_ui::Person p;
		p.name        = s.name;
		p.sessionPath = team::SessionPath(s);
		// The fallback colour is the role's, the same one the tree draws
		// initials in, so a person looks the same everywhere.
		if (fAgents != nullptr && !s.role.empty()) {
			if (const agents::Agent* a = fAgents->Find(s.role))
				p.hasColor = avatar::ParseColor(a->color, p.color);
		}
		roster.push_back(std::move(p));
	}
	return roster;
}


// Toggle the activity feed, mirroring the board's behaviour exactly:
// hiding it raises the chat window, so the shortcut is a switch rather
// than a one-way trip.
// The open activity tab and its index, or null / -1. Derived by scanning,
// never cached, for the reason given on _BoardTab.
activity_ui::ActivityView* ChatWindow::_ActivityTab(int32* indexOut) const
{
	if (indexOut != nullptr) *indexOut = -1;
	if (fTabView == nullptr) return nullptr;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		if (activity_ui::ActivityView* feed =
				dynamic_cast<activity_ui::ActivityView*>(
					fTabView->ContentAt(i))) {
			if (indexOut != nullptr) *indexOut = i;
			return feed;
		}
	}
	return nullptr;
}


// View ▸ Activity. Three-way like the board's toggle: open it, bring it
// forward, or close it when it is already the tab you are looking at.
void ChatWindow::_ToggleActivityWindow()
{
	int32 index = -1;
	activity_ui::ActivityView* const feed = _ActivityTab(&index);
	if (feed != nullptr && index >= 0) {
		if (fTabView->FrontContent() == feed)
			fTabView->CloseTabAt(index);
		else
			fTabView->SelectTabAt(index);
		return;
	}
	_ShowActivityWindow();
}


// Ensure the activity tab exists and is in front.
void ChatWindow::_ShowActivityWindow()
{
	if (fTabView == nullptr) return;

	int32 index = -1;
	if (_ActivityTab(&index) == nullptr) {
		activity_ui::ActivityView* feed =
			new activity_ui::ActivityView(BMessenger(this));
		feed->SetProjectName(paths::Leaf(fProjectDir));
		fTabView->AddTab(feed->TabLabel().c_str(), feed);
		index = fTabView->CountTabs() - 1;
	}
	fTabView->RefreshTabLabels();
	_FeedBoard();
	if (index >= 0) {
		fTabView->SelectTabAt(index);
		fTabView->EnsureSelectedIsDisplayed();
	}
	_SyncChromeToSession();
}


// The feed in a window of its own, so it can be watched while a turn runs
// in the conversation tab it would otherwise cover.
void ChatWindow::_ShowActivityInWindow()
{
	if (fActivityWindow == nullptr) {
		BRect frame = Frame();
		frame.OffsetBy(gui::ScalePx(60), gui::ScalePx(60));
		frame.right  = frame.left + gui::ScalePx(620);
		frame.bottom = frame.top  + gui::ScalePx(560);
		fActivityWindow = new activity_ui::ActivityWindow(frame,
			BMessenger(this));
		fActivityWindow->SetProjectName(paths::Leaf(fProjectDir));
		_FeedBoard();
		fActivityWindow->Show();
		return;
	}

	_FeedBoard();
	if (fActivityWindow->Lock()) {
		if (fActivityWindow->IsHidden()) fActivityWindow->Show();
		fActivityWindow->Activate(true);
		fActivityWindow->Unlock();
	}
}


// The reports tab, and its index, or null / -1. Scanned rather than
// cached, for the reason given on _BoardTab.
reports_ui::ReportsView* ChatWindow::_ReportsTab(int32* indexOut) const
{
	if (indexOut != nullptr) *indexOut = -1;
	if (fTabView == nullptr) return nullptr;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		if (reports_ui::ReportsView* view =
				dynamic_cast<reports_ui::ReportsView*>(
					fTabView->ContentAt(i))) {
			if (indexOut != nullptr) *indexOut = i;
			return view;
		}
	}
	return nullptr;
}


// View ▸ Reports. Three-way, like the board and the feed: open it, bring
// it forward, or close it when it is already the tab you are looking at.
void ChatWindow::_ToggleReports()
{
	int32 index = -1;
	reports_ui::ReportsView* const view = _ReportsTab(&index);
	if (view != nullptr && index >= 0) {
		if (fTabView->FrontContent() == view)
			fTabView->CloseTabAt(index);
		else
			fTabView->SelectTabAt(index);
		return;
	}
	_ShowReportsTab();
}


// Ensure the reports tab exists and is in front.
void ChatWindow::_ShowReportsTab()
{
	if (fTabView == nullptr) return;

	int32 index = -1;
	if (_ReportsTab(&index) == nullptr) {
		reports_ui::ReportsView* view =
			new reports_ui::ReportsView(BMessenger(this));
		view->SetProjectName(paths::Leaf(fProjectDir));
		view->SetZoomFactor(fReportsZoom);
		fTabView->AddTab(view->TabLabel().c_str(), view);
		index = fTabView->CountTabs() - 1;
	}
	fTabView->RefreshTabLabels();
	_FeedReports();
	if (index >= 0) {
		fTabView->SelectTabAt(index);
		fTabView->EnsureSelectedIsDisplayed();
	}
	_SyncChromeToSession();
}


// The reports in a window of their own, so one can be kept open beside
// the conversation it describes.
void ChatWindow::_ShowReportsInWindow()
{
	if (fReportsWindow == nullptr) {
		BRect frame = Frame();
		frame.OffsetBy(gui::ScalePx(60), gui::ScalePx(60));
		frame.right  = frame.left + gui::ScalePx(620);
		frame.bottom = frame.top  + gui::ScalePx(560);
		fReportsWindow = new reports_ui::ReportsWindow(frame,
			BMessenger(this));
		fReportsWindow->SetProjectName(paths::Leaf(fProjectDir));
		fReportsWindow->SetZoomFactor(fReportsZoom);
		_FeedReports();
		fReportsWindow->Show();
		return;
	}

	_FeedReports();
	if (fReportsWindow->Lock()) {
		if (fReportsWindow->IsHidden()) fReportsWindow->Show();
		fReportsWindow->Activate(true);
		fReportsWindow->Unlock();
	}
}


// ── Docs — the project's documentation, read in place ───────────────────
// The reports' shape exactly, minus everything team: no gating, no
// unread, no feed coupling. ROADMAP.md is the catalog's first entry, so
// opening the view opens the roadmap.

// Zoom whatever is in front. The conversation keeps its own per-tab
// factor; the docs and reports views keep theirs — so flipping between
// a zoomed roadmap and an unzoomed chat does not fight over one number.
void ChatWindow::_ZoomFront(int delta)
{
	BView* const front = fTabView != nullptr ? fTabView->FrontContent()
	                                         : nullptr;
	if (docs_ui::DocsView* docs = dynamic_cast<docs_ui::DocsView*>(front)) {
		docs->Zoom(delta);
		return;
	}
	if (reports_ui::ReportsView* reports =
			dynamic_cast<reports_ui::ReportsView*>(front)) {
		reports->Zoom(delta);
		return;
	}
	if (usage_ui::UsageView* usage =
			dynamic_cast<usage_ui::UsageView*>(front)) {
		usage->Zoom(delta);
		return;
	}
	if (_Tab() != nullptr) _Tab()->Zoom(delta);
}


void ChatWindow::_ToggleDocs()
{
	int32 index = -1;
	docs_ui::DocsView* const view = _DocsTab(&index);
	if (view != nullptr && index >= 0 && fTabView->FrontContent() == view) {
		fTabView->CloseTabAt(index);
		return;
	}

	// Everything that OPENS the view goes through _ShowDocsTab(), whether
	// the tab exists yet or not, so that bringing an existing tab forward
	// rescans the catalog: a document added since the tab was opened would
	// otherwise stay invisible until the tab was closed and reopened.
	// Rescanning is a directory scan of a dozen small files, and SetDocs()
	// keeps the open document open across it.
	_ShowDocsTab();
}


void ChatWindow::_ShowDocsTab()
{
	if (fTabView == nullptr) return;

	int32 index = -1;
	if (_DocsTab(&index) == nullptr) {
		docs_ui::DocsView* view =
			new docs_ui::DocsView(BMessenger(this));
		view->SetProjectName(paths::Leaf(fProjectDir));
		view->SetZoomFactor(fDocsZoom);
		fTabView->AddTab(view->TabLabel().c_str(), view);
		index = fTabView->CountTabs() - 1;
	}
	fTabView->RefreshTabLabels();
	_FeedDocs();
	if (index >= 0) {
		fTabView->SelectTabAt(index);
		fTabView->EnsureSelectedIsDisplayed();
	}
	_SyncChromeToSession();
}


void ChatWindow::_ShowDocsInWindow()
{
	if (fDocsWindow == nullptr) {
		BRect frame = Frame();
		frame.OffsetBy(gui::ScalePx(80), gui::ScalePx(80));
		frame.right  = frame.left + gui::ScalePx(720);
		frame.bottom = frame.top  + gui::ScalePx(560);
		fDocsWindow = new docs_ui::DocsWindow(frame, BMessenger(this));
		fDocsWindow->SetProjectName(paths::Leaf(fProjectDir));
		fDocsWindow->SetZoomFactor(fDocsZoom);
		_FeedDocs();
		fDocsWindow->Show();
		return;
	}

	_FeedDocs();
	if (fDocsWindow->Lock()) {
		if (fDocsWindow->IsHidden()) fDocsWindow->Show();
		fDocsWindow->Activate(true);
		fDocsWindow->Unlock();
	}
}


docs_ui::DocsView* ChatWindow::_DocsTab(int32* indexOut) const
{
	if (indexOut != nullptr) *indexOut = -1;
	if (fTabView == nullptr) return nullptr;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		if (docs_ui::DocsView* view =
				dynamic_cast<docs_ui::DocsView*>(fTabView->ContentAt(i))) {
			if (indexOut != nullptr) *indexOut = i;
			return view;
		}
	}
	return nullptr;
}


void ChatWindow::_FeedDocs()
{
	docs_ui::DocsView* const tab = _DocsTab();
	if (tab == nullptr && fDocsWindow == nullptr) return;
	const std::vector<docs::Doc> catalog = docs::Catalog(fProjectDir);
	if (tab != nullptr) {
		tab->SetProjectName(paths::Leaf(fProjectDir));
		tab->SetDocs(catalog);
	}
	if (fDocsWindow != nullptr && fDocsWindow->Lock()) {
		fDocsWindow->SetProjectName(paths::Leaf(fProjectDir));
		fDocsWindow->SetDocs(catalog);
		fDocsWindow->Unlock();
	}
}


// ── Usage — the account's allowance, and what is left of it ─────────────
// The docs' shape exactly: no gating, no unread, no feed coupling. The
// data costs nothing to read (it is the headers of replies we already
// received), so every path that opens the view also refreshes it.

void ChatWindow::_ToggleUsage()
{
	int32 index = -1;
	usage_ui::UsageView* const view = _UsageTab(&index);
	if (view != nullptr && index >= 0 && fTabView->FrontContent() == view) {
		fTabView->CloseTabAt(index);
		return;
	}

	// Like the docs view, everything that opens this goes through
	// _ShowUsageTab() so that bringing an existing tab forward re-reads
	// the headers: turns taken since the tab was last looked at would
	// otherwise leave it showing a stale percentage, which is the one
	// thing a gauge must not do.
	_ShowUsageTab();
}


void ChatWindow::_ShowUsageTab()
{
	if (fTabView == nullptr) return;

	int32 index = -1;
	if (_UsageTab(&index) == nullptr) {
		usage_ui::UsageView* view =
			new usage_ui::UsageView(BMessenger(this));
		view->SetProjectName(paths::Leaf(fProjectDir));
		view->SetZoomFactor(fUsageZoom);
		fTabView->AddTab(view->TabLabel().c_str(), view);
		index = fTabView->CountTabs() - 1;
	}
	fTabView->RefreshTabLabels();
	_FeedUsage();
	if (index >= 0) {
		fTabView->SelectTabAt(index);
		fTabView->EnsureSelectedIsDisplayed();
	}
	_SyncChromeToSession();
}


void ChatWindow::_ShowUsageInWindow()
{
	if (fUsageWindow == nullptr) {
		BRect frame = Frame();
		frame.OffsetBy(gui::ScalePx(100), gui::ScalePx(100));
		frame.right  = frame.left + gui::ScalePx(420);
		frame.bottom = frame.top  + gui::ScalePx(420);
		fUsageWindow = new usage_ui::UsageWindow(frame, BMessenger(this));
		fUsageWindow->SetProjectName(paths::Leaf(fProjectDir));
		fUsageWindow->SetZoomFactor(fUsageZoom);
		_FeedUsage();
		fUsageWindow->Show();
		return;
	}

	_FeedUsage();
	if (fUsageWindow->Lock()) {
		if (fUsageWindow->IsHidden()) fUsageWindow->Show();
		fUsageWindow->Activate(true);
		fUsageWindow->Unlock();
	}
}


usage_ui::UsageView* ChatWindow::_UsageTab(int32* indexOut) const
{
	if (indexOut != nullptr) *indexOut = -1;
	if (fTabView == nullptr) return nullptr;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		if (usage_ui::UsageView* view =
				dynamic_cast<usage_ui::UsageView*>(fTabView->ContentAt(i))) {
			if (indexOut != nullptr) *indexOut = i;
			return view;
		}
	}
	return nullptr;
}


void ChatWindow::_FeedUsage()
{
	usage_ui::UsageView* const tab = _UsageTab();
	if (tab == nullptr && fUsageWindow == nullptr) return;

	// The account's limits come from the header cache, which the views
	// read for themselves in Refresh(). What they cannot know is which
	// conversation is in front, so the per-session tally is assembled
	// here and pushed — that way a tab and a window show the same
	// session rather than each guessing.
	usage_ui::SessionSummary summary;
	if (ChatTabView* const chat = _Tab()) {
		if (ChatSession* const session = chat->Session()) {
			const models::PriceEntry price =
				models::GetPrice(session->Model(), nlohmann::json());
			summary.valid        = true;
			summary.model        = session->Model();
			summary.turns        = session->TurnCount();
			summary.inputTokens  = session->InputTokens();
			summary.outputTokens = session->OutputTokens();
			summary.estCost =
				(session->InputTokens()  / 1'000'000.0) * price.input
			  + (session->OutputTokens() / 1'000'000.0) * price.output;
		}
	}

	if (tab != nullptr) {
		tab->SetProjectName(paths::Leaf(fProjectDir));
		tab->SetSessionSummary(summary);
		tab->Refresh();
	}
	if (fUsageWindow != nullptr && fUsageWindow->Lock()) {
		fUsageWindow->SetProjectName(paths::Leaf(fProjectDir));
		fUsageWindow->SetSessionSummary(summary);
		fUsageWindow->Refresh();
		fUsageWindow->Unlock();
	}
}


// The assignees a scheduled job may be given, for the editor's menu.
//
// Roles first, and only roles that someone actually holds: offering an
// empty role would create a job that can never run, which is the same
// silent failure as a misspelled name by another route. Then the
// individuals, for the case where a specific person is wanted.
//
// The stored value is a bare name or a canonical role name, because that
// is what team::Match resolves — a decorated label would match nothing.
// Labels show the role's title where it has one, since that is what the
// rest of the UI calls it.
static std::vector<schedule_ui::Assignee> ScheduleAssignees(
	const std::vector<team::Member>& members,
	const agents::RegistryPtr& registry)
{
	auto titleOf = [&registry](const std::string& role) {
		const agents::Agent* a = registry ? registry->Find(role) : nullptr;
		return (a != nullptr && !a->title.empty()) ? a->title : role;
	};

	std::vector<schedule_ui::Assignee> out;
	// Distinct roles, in the order the team file lists them, with a count
	// so the user can see which have cover and which rest on one person.
	std::vector<std::string> seen;
	for (const team::Member& m : members) {
		if (m.role.empty()) continue;
		if (std::find(seen.begin(), seen.end(), m.role) != seen.end()) continue;
		seen.push_back(m.role);
		int holders = 0;
		for (const team::Member& other : members)
			if (other.role == m.role) ++holders;
		schedule_ui::Assignee a;
		a.value  = m.role;
		a.label  = titleOf(m.role);
		if (holders > 1)
			a.label += "  (" + std::to_string(holders) + " people)";
		a.isRole = true;
		out.push_back(a);
	}
	for (const team::Member& m : members) {
		if (m.name.empty()) continue;
		schedule_ui::Assignee a;
		a.value  = m.name;
		a.label  = m.role.empty() ? m.name
		                          : m.name + "  (" + titleOf(m.role) + ")";
		a.isRole = false;
		out.push_back(a);
	}
	return out;
}


// A schedule is project state, so without a project there is nowhere to
// keep one. Said plainly rather than opening an empty view whose New
// button would silently do nothing.
bool ChatWindow::_HasProjectForSchedule()
{
	if (!fProjectDir.empty()) return true;
	BAlert* a = new BAlert("Scheduled Jobs",
		"Choose a project directory first: scheduled jobs are kept with the "
		"project, in .claude/schedules.",
		"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
	a->Go(nullptr);
	return false;
}


schedule_ui::ScheduleView* ChatWindow::_ScheduleTab(int32* indexOut) const
{
	if (indexOut != nullptr) *indexOut = -1;
	if (fTabView == nullptr) return nullptr;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		if (schedule_ui::ScheduleView* view =
				dynamic_cast<schedule_ui::ScheduleView*>(
					fTabView->ContentAt(i))) {
			if (indexOut != nullptr) *indexOut = i;
			return view;
		}
	}
	return nullptr;
}


void ChatWindow::_ToggleSchedule()
{
	int32 index = -1;
	schedule_ui::ScheduleView* const view = _ScheduleTab(&index);
	if (view != nullptr && index >= 0) {
		if (fTabView->FrontContent() == view)
			fTabView->CloseTabAt(index);
		else
			fTabView->SelectTabAt(index);
		return;
	}
	_ShowScheduleTab();
}


void ChatWindow::_ShowScheduleTab()
{
	if (fTabView == nullptr) return;
	if (!_HasProjectForSchedule()) return;

	int32 index = -1;
	if (_ScheduleTab(&index) == nullptr) {
		schedule_ui::ScheduleView* view =
			new schedule_ui::ScheduleView(BMessenger(this));
		view->SetProjectName(paths::Leaf(fProjectDir));
		fTabView->AddTab(view->TabLabel().c_str(), view);
		index = fTabView->CountTabs() - 1;
	}
	fTabView->RefreshTabLabels();
	_FeedSchedule();
	if (index >= 0) {
		fTabView->SelectTabAt(index);
		fTabView->EnsureSelectedIsDisplayed();
	}
	// The schedule is not a conversation, so the chrome derived from one
	// has to be re-synced: _Session() is null with this tab in front.
	_SyncChromeToSession();
}


void ChatWindow::_ShowScheduleInWindow()
{
	if (!_HasProjectForSchedule()) return;

	if (fScheduleWindow == nullptr) {
		BRect frame = Frame();
		frame.OffsetBy(gui::ScalePx(80), gui::ScalePx(80));
		frame.right  = frame.left + gui::ScalePx(640);
		frame.bottom = frame.top  + gui::ScalePx(520);
		fScheduleWindow = new schedule_ui::ScheduleWindow(frame,
			BMessenger(this));
		fScheduleWindow->SetProjectName(paths::Leaf(fProjectDir));
		_FeedSchedule();
		fScheduleWindow->Show();
		return;
	}

	_FeedSchedule();
	if (fScheduleWindow->Lock()) {
		if (fScheduleWindow->IsHidden()) fScheduleWindow->Show();
		fScheduleWindow->Activate(true);
		fScheduleWindow->Unlock();
	}
}


// Push the current schedule at the window, if it is open. Called whenever
// a job changes, and whenever one runs — a run rewrites last_run, which is
// half of what each row shows.
void ChatWindow::_FeedSchedule()
{
	int32 index = -1;
	schedule_ui::ScheduleView* const tab = _ScheduleTab(&index);
	if (tab == nullptr && fScheduleWindow == nullptr) return;

	const std::vector<schedule::Job> jobs = schedule::List(fProjectDir);
	const std::vector<schedule_ui::Assignee> roster =
		ScheduleAssignees(team::Load(fProjectDir), _Agents());

	// The tab lives in this window's looper, so it is fed directly — no
	// Lock(), which would deadlock on our own thread.
	if (tab != nullptr) {
		tab->SetProjectName(paths::Leaf(fProjectDir));
		tab->SetRoster(roster);
		tab->SetJobs(jobs);
		// The label carries the live-job count, as the feed's does its
		// unread count: RefreshTabLabels only relabels conversations, so
		// nothing overwrites this.
		if (index >= 0)
			fTabView->SetTabLabelAt(index, tab->TabLabel().c_str());
	}

	if (fScheduleWindow != nullptr && fScheduleWindow->Lock()) {
		fScheduleWindow->SetProjectName(paths::Leaf(fProjectDir));
		fScheduleWindow->SetRoster(roster);
		fScheduleWindow->SetJobs(jobs);
		fScheduleWindow->Unlock();
	}
}


// Read the reports directory once and push the result at whichever
// surfaces are open. Mirrors _FeedBoard: the directory is the single
// source, and a view that is not open costs nothing.
void ChatWindow::_FeedReports()
{
	reports_ui::ReportsView* const tab = _ReportsTab();
	if (tab == nullptr && fReportsWindow == nullptr) return;

	const std::vector<reports::Report> list = reports::List(fProjectDir);

	if (tab != nullptr) {
		tab->SetProjectName(paths::Leaf(fProjectDir));
		tab->SetReports(list);
		int32 index = -1;
		if (_ReportsTab(&index) != nullptr && index >= 0)
			fTabView->SetTabLabelAt(index, tab->TabLabel().c_str());
	}
	if (fReportsWindow != nullptr && fReportsWindow->Lock()) {
		fReportsWindow->SetReports(list);
		fReportsWindow->Unlock();
	}
}


// The project timer, once a minute.
//
// An agent has no clock and no existence between turns: it acts only when
// something speaks to it. A role whose job is periodic rather than
// reactive — writing the hourly report, walking the board — therefore
// never acts at all unless something wakes it, which is what this does.
//
// Only roles that ask for it are woken. `schedule:` in the role's
// frontmatter is the whole opt-in, so a project with no scheduled roles
// pays one map lookup a minute and nothing else.
void ChatWindow::_ScheduleTick()
{
	if (fProjectDir.empty() || fTabView == nullptr) return;
	// Simple mode has no team and no schedule, so nothing here should be
	// waking on a timer and nothing should run unattended.
	if (!fTeamMode) return;
	const agents::RegistryPtr registry = _Agents();
	if (!registry) return;

	const time_t now = std::time(nullptr);

	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		ChatTabView* const tab = fTabView->TabAt(i);
		if (tab == nullptr || tab->Session() == nullptr) continue;
		ChatSession* const session = tab->Session();

		// Only a named person: an unnamed scratch conversation that
		// happens to carry a role is not somebody with a job.
		if (session->Person().empty()) continue;

		const agents::Agent* const role = registry->Find(session->Role());
		if (role == nullptr || role->schedule <= 0) continue;

		// Never interrupt a turn in progress — neither the user's nor a
		// delegated one. The tick is not urgent; it will come round again
		// in a minute.
		if (session->IsBusy()) continue;

		auto it = fLastScheduled.find(session->Person());
		if (it == fLastScheduled.end()) {
			// First sight. Start their clock rather than firing now, so
			// opening a window does not set every scheduled role going
			// at once.
			fLastScheduled[session->Person()] = now;
			continue;
		}
		if (now - it->second < static_cast<time_t>(role->schedule) * 60)
			continue;

		// Claim the session for the timer's turn here, on the window
		// thread where the pointer is known good; the detached thread
		// below runs with that claim, so the tab cannot be closed under
		// it (Retire refuses). Losing the race to a colleague's Ask just
		// means trying again next tick.
		if (!session->Claim()) continue;

		// Claim the slot before the turn starts. The turn runs detached
		// and takes minutes; leaving the timestamp until it finished
		// would let the next tick start a second one on top of it.
		it->second = now;

		const int everyMin = role->schedule;

		// Tell them when they last actually filed, so a check-in cannot
		// drift on a false premise. This is not bookkeeping: a tech lead
		// reported three check-ins in a row as filed having never called
		// the Report tool, and nothing contradicted it, because a
		// scheduled turn's reply goes nowhere. The filesystem is the only
		// honest answer to "did I do this", so it is quoted here rather
		// than trusted to memory the role does not have.
		std::string sinceLast;
		if (!fProjectDir.empty()) {
			const time_t last = reports::LastBy(fProjectDir, session->Person());
			if (last == 0) {
				sinceLast = "\n\nYou have never filed a report on this "
				            "project. If your role says to file one, this "
				            "is the first.";
			} else {
				const long mins = static_cast<long>(now - last) / 60;
				sinceLast = "\n\nYour last filed report was "
				          + std::to_string(mins) + " minutes ago. That is "
				          "read from disk, not from memory: if you believe "
				          "you filed one more recently than that, you did "
				          "not \xE2\x80\x94 saying so in a reply is not "
				          "calling the Report tool.";
			}
		}

		const std::string request =
			"Scheduled check-in. This is the project timer, not a person: "
			"nobody is waiting on a reply, and it fires every "
			+ std::to_string(everyMin) + " minutes.\n\n"
			"Do the periodic part of your role now, the part your "
			"instructions say to do on a schedule. Use your tools. If "
			"there is genuinely nothing to do since last time, say so in "
			"one line and stop — an empty check-in is a fine outcome and "
			"much better than inventing work to justify the slot."
			+ sinceLast;

		ChatSession* const target = session;
		BMessenger me(this);
		// Detached, like a board card: the window must stay responsive
		// while this runs, which is the entire point of a timer that
		// does not block the user.
		std::thread([target, request, me]() {
			std::atomic<bool> cancel { false };
			api::ScopedCancelFlag cancelScope(&cancel);
			std::string reply, error;
			target->RunDelegatedTurn("the project timer", request,
			                         &reply, &error);
			// Nothing collects the reply: a scheduled turn's output is
			// whatever it wrote down (a report, a board card, a message
			// to a colleague), not a value returned to a caller. The
			// window is told only so the views refresh.
			me.SendMessage(gui::MSG_REPORTS_CHANGED);
			me.SendMessage(gui::MSG_BOARD_CHANGED);
		}).detach();
	}

	// The jobs half of the same tick.
	_ScheduleJobsTick(now);
}


// Start every scheduled job whose interval has elapsed (schedule.h).
//
// Unlike the role sweep above, this does not need a tab to be open: a job
// names its assignee, and _RunTask opens and claims them on demand. A job
// is therefore the only kind of scheduled work that happens whether or
// not the person is on screen — which is the point, since a schedule the
// user has to keep a tab open for is not a schedule.
void ChatWindow::_ScheduleJobsTick(time_t now)
{
	if (fProjectDir.empty()) return;
	for (const schedule::Job& job : schedule::Due(fProjectDir, now))
		_RunScheduledJob(job);
}


// Start one job: post it as a board card, then run that card.
//
// Going through the board is deliberate and not merely convenient. A job
// run needs exactly what a card already has — an assignee resolved
// through the team file, a session opened and claimed, a detached turn, a
// Doing/Done/Blocked record and a reply filed where the user can read it
// — and none of that is worth a second implementation that would drift
// from the first.
//
// The clock is advanced only if the run actually started. A job whose
// assignee is busy or missing makes no API call and leaves its interval
// alone, so the next tick tries again a minute later rather than waiting
// a full period; the card is removed so a person busy for an hour does
// not leave sixty dead cards behind.
bool ChatWindow::_RunScheduledJob(const schedule::Job& job)
{
	schedule::Job full;
	// List() does not read bodies, and the body IS the prompt.
	if (!schedule::Read(job.path, full) || full.prompt.empty()) return false;

	const std::string cardPath = board::Post(fProjectDir, full.prompt,
		full.assignee, "the schedule (" + full.title + ")",
		board::Status::Todo);
	if (cardPath.empty()) return false;

	if (!_RunTask(cardPath, /*quiet=*/true)) {
		// Nobody free to take it. No alert: the timer fires with nobody
		// watching, and a dialog raised by a clock is a dialog the user
		// did not ask for.
		board::Delete(cardPath);
		return false;
	}

	fScheduledCards[cardPath] = full.path;
	// From the start, not the finish: a job whose run takes longer than
	// its interval must not become a job that runs continuously.
	schedule::NoteRun(full.path, std::time(nullptr), cardPath);
	_FeedSchedule();
	return true;
}


void ChatWindow::_RunScheduledJobNow(const BMessage* msg)
{
	const char* path = nullptr;
	if (msg == nullptr || msg->FindString("path", &path) != B_OK
	    || path == nullptr)
		return;
	schedule::Job job;
	if (!schedule::Read(path, job)) return;
	// Deliberately ignores both the interval and the enabled flag: "run
	// now" is the user (or the tech lead) asking for this one run, which
	// is a different question from whether the job is due or live.
	_RunScheduledJob(job);
}


// Rebuild the tree from the BFS session store. This is a per-project
// browser (a window is one project): a session is shown if it belongs to
// this project, or if it predates projects and so belongs to none yet —
// hiding those would strand every conversation from before the attribute
// existed. Opening one here and letting it auto-save files it under this
// project, so the legacy set migrates itself as it is used. A window with
// no project set has nothing to filter by and shows everything.
// How long to wait after the first filesystem change before rebuilding the
// tree. Long enough to swallow the burst a single save produces, short
// enough that an external edit feels immediate.
static constexpr bigtime_t kTreeRefreshDelay = 400000;   // 0.4s


void ChatWindow::_RefreshSessionList()
{
	if (fTree == nullptr) return;

	// People come from <project>/.claude/team only: a session is shown as
	// a person when the team file names it, under the name and role the
	// file gives. A session that carries a person but is not in the file
	// is not on this team and is not shown. Plain chats (no person) keep
	// the old rule: unfiled ones are browsable in any window.
	const std::vector<team::Member> members = team::Load(fProjectDir);
	std::vector<session::SessionInfo> shown;
	for (session::SessionInfo s : session::List()) {
		if (const team::Member* m = team::FindBySession(members, s.path)) {
			s.person = m->name;
			s.role   = m->role;
			shown.push_back(s);
			continue;
		}
		if (!s.person.empty()) continue;
		if (!fProjectDir.empty() && !s.project.empty()
		    && !paths::SameProject(s.project, fProjectDir))
			continue;
		shown.push_back(s);
	}

	// The team is the agent registry for THIS project: the user library
	// plus <root>/.claude/agents. Held by the window rather than in a
	// process-wide vector, which is what keeps two project windows apart:
	// a window is one project (§12.1), so its roles are its own. Every
	// window-thread lookup goes through fAgents, and each session carries
	// the same snapshot to its worker thread.
	fAgents = agents::Load(paths::UserAgentsDir(),
	                       paths::ProjectAgentsDir(fProjectDir));

	// Skills too, for the same reason and by the same route: an edited or
	// new SKILL.md reaches this refresh through the node monitor
	// (_RearmWatches), and the project's cached set is replaced. Open
	// conversations pick it up on their next turn — a running turn keeps
	// the set it started with (skills::ScopedSkills), so no reply obeys
	// two versions of one procedure.
	skills::Load(paths::UserSkillsDir(), skills::SkillsDirFor(fProjectDir));
	_RefreshSkillMenu(false);
	// Push the fresh snapshot onto every tab, so an edited or deleted role
	// takes effect in conversations already open rather than only in ones
	// started afterwards.
	if (fTabView != nullptr) {
		bool relabel = false;
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab == nullptr || tab->Session() == nullptr) continue;
			ChatSession* session = tab->Session();
			session->SetAgents(fAgents);
			// The team file is authoritative for a member's name and
			// role; the session file only mirrors them. Push the file's
			// values onto open tabs, so the name a person answers to in
			// their system prompt is the one Ask and the tree use — and
			// an edit to .claude/team takes effect without reopening.
			if (const team::Member* m = team::FindBySession(members,
					session->SessionPath())) {
				if (session->Person() != m->name) {
					session->SetPerson(m->name);
					relabel = true;
				}
				if (session->Role() != m->role) session->SetRole(m->role);
			}
		}
		if (relabel) fTabView->RefreshTabLabels();
	}
	std::vector<RoleInfo> roles;
	for (const agents::Agent& a : fAgents->All())
		roles.push_back({ a.name, a.color, a.title });
	fTree->SetProjectName(paths::Leaf(fProjectDir));
	fTree->SetTeam(roles, shown);

	// Benches, from the project's .claude/benches. Re-read on every tree
	// refresh — the node monitor already watches .claude/ for the team
	// file — so adding a bench or fixing a host takes effect at once. The
	// monitor starts on first sight of a list and is only fed afterwards;
	// a project without the file never starts one.
	const std::vector<bench::Bench> benches = bench::Load(fProjectDir);
	if (!benches.empty() && !fBenchMonitor) {
		BMessenger self(this);
		fBenchMonitor = std::make_unique<bench::Monitor>([self] {
			self.SendMessage(gui::MSG_BENCH_STATUS);
		});
	}
	if (fBenchMonitor) {
		fBenchMonitor->SetBenches(benches);
		fTree->SetBenches(fBenchMonitor->Snapshot());
	}

	// Unread board messages per person, so the tree answers "who is
	// waiting to be read" without the feed being open. Counted from the
	// sender's side, the way a chat client's contact list does it: a
	// person is bold because THEY said something you have not read.
	//
	// SetTeam rebuilt the rows, so this has to follow it.
	_RefreshUnreadCounts();
	// Tasks are not in the tree: the board is its own window (§14).
	_FeedBoard();
	_SyncTreeOpenState();

	// The team file is read on every refresh, and it is what decides the
	// mode — so this is also where a team appearing or being deleted
	// outside the app (a clone, a git pull, a hand-edit) is picked up.
	_SyncModeToProject();

	// Rebuilding the tree is also when the set of files worth watching can
	// have changed, so the watches are re-armed from the same place.
	_RearmWatches();
}

// Re-mark which conversations are open in a tab and which is in front.
// Called on every tab switch; it touches no files.
void ChatWindow::_SyncTreeOpenState()
{
	if (fTree == nullptr) return;
	std::set<std::string> open;
	std::set<std::string> waiting;
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab && tab->Session() && !tab->Session()->SessionPath().empty()) {
				open.insert(tab->Session()->SessionPath());
				// Gathered on the same walk: "waiting on you" is a
				// property of an open conversation, so it can never be
				// set on a row whose session is not in a tab.
				if (tab->Session()->IsAwaitingInput())
					waiting.insert(tab->Session()->SessionPath());
			}
		}
	}
	const std::string front = (_Session() != nullptr)
		? _Session()->SessionPath() : std::string();
	fTree->SetOpenSessions(open, front);
	fTree->SetWaitingSessions(waiting);
}

// ---------------------------------------------------------------------------
// People
// ---------------------------------------------------------------------------

// A person's name is how Ask/Assign reach them (FindByPersonOrRole matches
// case-insensitively, first hit wins), so two people in one project must
// never share one. This is the single check both creation and rename go
// through. "This project" is the team file, <project>/.claude/team.
bool ChatWindow::_PersonNameTaken(const std::string& name,
                                  const std::string& exceptPath,
                                  session::SessionInfo* holder) const
{
	auto lower = [](std::string s) {
		for (char& c : s)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return s;
	};
	const std::string want = lower(name);
	if (want.empty()) return false;

	// The team file is the namespace: names route Ask/Assign, and the
	// file is the only place they are looked up.
	for (const team::Member& m : team::Load(fProjectDir)) {
		const std::string path = team::SessionPath(m);
		if (!exceptPath.empty() && path == exceptPath) continue;
		if (lower(m.name) == want) {
			if (holder) {
				*holder = session::SessionInfo();
				holder->path = path;
				holder->person = m.name;
				holder->role = m.role;
			}
			return true;
		}
	}
	return false;
}

// Double-click on a role in the tree (or its "New person"). A person is a
// long-lived conversation held in a role, with a name: open a new tab the
// usual way — inheriting the front tab's settings — bind it to the role,
// give it a generated name, and save it at once so the person exists in
// the tree from this moment rather than after their first turn. The
// role's own model, if its definition names one, replaces the inherited
// model: starting a conversation AS a developer is a more specific
// statement than "same as the tab I was looking at".
void ChatWindow::_NewSessionInRole(const std::string& role)
{
	// A person exists only as a line in <project>/.claude/team; a window
	// with no project has no team file to put them in.
	if (fProjectDir.empty()) {
		BAlert* a = new BAlert("New person", "Open a project first: a team "
			"lives in the project's .claude/team file.", "OK", nullptr,
			nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
		return;
	}
	// Draw until the name is free in this project. The pool is ~1700
	// names, so a handful of draws is plenty until a project has hundreds
	// of people; past that, number the name rather than spin.
	std::string name;
	for (int attempt = 0; attempt < 32; ++attempt) {
		name = namegen::Generate();
		if (!_PersonNameTaken(name, std::string())) break;
		name.clear();
	}
	if (name.empty()) {
		const std::string base = namegen::Generate();
		for (int n = 2; ; ++n) {
			name = base + " " + std::to_string(n);
			if (!_PersonNameTaken(name, std::string())) break;
		}
	}

	_NewTab();
	ChatSession* session = _Session();
	if (session == nullptr) return;
	session->SetRole(role);
	session->SetPerson(name);

	if (const agents::Agent* agent = _Agents()->Find(role)) {
		if (!agent->model.empty()) {
			session->SetModel(config::ResolveModel(agent->model,
				fProjectDefaultModel, session->ConfigModel(), std::string()));
			if (_Tab() != nullptr) _Tab()->UpdateTokenBarPrice();
		}
	}
	session->Save();
	std::string file = session->SessionPath();
	file = file.substr(file.rfind('/') + 1);
	if (file.size() > 8 && file.compare(file.size() - 8, 8, ".session") == 0)
		file.resize(file.size() - 8);
	// The team file is the only record that this person exists. Either
	// failure leaves a conversation nobody can see or reach, so say so
	// rather than letting the new person silently vanish on refresh.
	std::string failure;
	if (session->SessionPath().empty())
		failure = "Their conversation could not be saved to "
		          + paths::SessionsDir() + ".";
	else if (!team::Append(fProjectDir, { name, role, file }))
		failure = "They could not be added to " + team::Path(fProjectDir)
		          + ".";
	if (!failure.empty()) {
		BAlert* a = new BAlert("New person", (name + " was not added to the "
			"team. " + failure + "\n\nThe conversation stays open in its "
			"tab, but is not on the team.").c_str(), "OK", nullptr, nullptr,
			B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go(nullptr);
		session->SetPerson(std::string());
	}
	// The face is initials in the role colour by default (nothing stored);
	// Choose picture… offers the pool and the user's own images.
	_SyncChromeToSession();
	_RefreshSessionList();
}

// Create this project's team from the shipped template.
//
// Called when the user switches a team-less project into Team mode: Team
// mode IS the team, so offering it for a project with nobody on it would
// show a sidebar and four empty views. Rather than refuse, give the
// project the default team.
//
// Two things make this more than a file copy:
//
//   The ROLES come too. A team line names a role id, and a role that no
//   agent file defines gives a person no persona and no tool list. The
//   template's agents/ is copied into <project>/.claude/agents/ — into
//   the project, not the user library, so the team travels with a clone
//   the way this repo's own does. An existing file of the same name is
//   never overwritten: a project that has tailored its developer role
//   keeps it.
//
//   Each person gets a CONVERSATION. A member whose session field is
//   empty is skipped by Ask, by the board runner and by the schedule
//   (they all resolve through team::SessionPath), so a team created
//   without session files would look right in the tree and be unable to
//   do anything. The sessions are built directly rather than through
//   _NewSessionInRole: that opens a tab per person, and nine tabs is not
//   a welcome.
bool ChatWindow::_CreateTeamFromTemplate()
{
	if (fProjectDir.empty()) {
		BAlert* a = new BAlert("Team", "Open a project first: a team lives "
			"in the project's .claude/team file.", "OK", nullptr, nullptr,
			B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
		return false;
	}
	// Never add to a team that exists. The caller checks too, but this is
	// the guarantee: a second pass would duplicate every role.
	if (_ProjectHasTeam()) return true;

	const std::string templateDir = paths::TemplateDir("team");
	if (templateDir.empty()) {
		BAlert* a = new BAlert("Team",
			"The team template is not installed, so there is nothing to "
			"create a team from.\n\nIt is normally at "
			"/boot/system/data/claude-cli/templates/team. You can still "
			"build a team by hand: add roles in the sidebar and a person "
			"in each.",
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
		return false;
	}

	// The roster: one role id per line, '#' comments and blanks ignored.
	std::vector<std::string> roles;
	{
		std::ifstream in(templateDir + "/roster");
		std::string line;
		while (std::getline(in, line)) {
			const size_t start = line.find_first_not_of(" \t\r");
			if (start == std::string::npos || line[start] == '#') continue;
			size_t end = line.find_last_not_of(" \t\r");
			roles.push_back(line.substr(start, end - start + 1));
		}
	}
	if (roles.empty()) {
		BAlert* a = new BAlert("Team",
			("The team template at " + templateDir + " lists nobody, so it "
			 "would create an empty team.").c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
		return false;
	}

	// The role definitions, before the people — a person created for a
	// role the registry does not know yet would get no model and no
	// persona.
	const std::string agentsDir = paths::ProjectAgentsDir(fProjectDir);
	paths::MkdirP(agentsDir);
	if (DIR* d = opendir((templateDir + "/agents").c_str())) {
		while (const dirent* e = readdir(d)) {
			const std::string name = e->d_name;
			if (name.size() < 4 || name[0] == '.'
			    || name.compare(name.size() - 3, 3, ".md") != 0)
				continue;
			const std::string dest = agentsDir + "/" + name;
			if (access(dest.c_str(), F_OK) == 0) continue;   // keep theirs
			std::ifstream src(templateDir + "/agents/" + name,
			                  std::ios::binary);
			std::ofstream out(dest, std::ios::binary | std::ios::trunc);
			if (src && out) out << src.rdbuf();
		}
		closedir(d);
	}
	// The copies are on disk, so the next lookup must not answer from the
	// snapshot taken before them.
	fAgents.reset();

	// The people. Each is a saved conversation plus a line in the team
	// file; a person who gets one without the other is a ghost, so a
	// failure to save stops the run rather than filing a name with no
	// conversation behind it.
	const config::Config cfg = config::Load();
	const config::Auth auth = config::ResolveAuth();
	int made = 0;
	std::string failure;
	for (const std::string& role : roles) {
		std::string name;
		for (int attempt = 0; attempt < 32 && name.empty(); ++attempt) {
			name = namegen::Generate();
			if (_PersonNameTaken(name, std::string())) name.clear();
		}
		if (name.empty()) continue;

		std::string model = config::ResolveModel(std::string(),
			fProjectDefaultModel, cfg.model, std::string());
		if (const agents::Agent* agent = _Agents()->Find(role)) {
			if (!agent->model.empty())
				model = config::ResolveModel(agent->model,
					fProjectDefaultModel, cfg.model, std::string());
		}

		// A session with no tab and no event target: it is created only to
		// be written to disk, and is opened in a tab later by whoever
		// first asks the person for something.
		auto session = std::make_unique<ChatSession>(auth, model,
			cfg.max_tokens, cfg.system, std::string());
		session->SetProjectDir(fProjectDir);
		session->SetAgents(_Agents());
		session->SetTeamMode(true);
		session->SetRole(role);
		session->SetPerson(name);
		session->Save();

		std::string file = session->SessionPath();
		if (file.empty()) {
			failure = "Their conversation could not be saved to "
			        + paths::SessionsDir() + ".";
			break;
		}
		file = file.substr(file.rfind('/') + 1);
		if (file.size() > 8
		    && file.compare(file.size() - 8, 8, ".session") == 0)
			file.resize(file.size() - 8);
		if (!team::Append(fProjectDir, { name, role, file })) {
			failure = "They could not be added to " + team::Path(fProjectDir)
			        + ".";
			break;
		}
		++made;
	}

	if (!failure.empty()) {
		BAlert* a = new BAlert("Team",
			("The team was only partly created: " + std::to_string(made)
			 + " of " + std::to_string(roles.size()) + " people. " + failure
			 + "\n\nWhat was created stays; add the rest in the sidebar.")
				.c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
	}
	return made > 0;
}


void ChatWindow::_RenamePerson(){
	if (fTree == nullptr) return;
	std::string path, title;
	if (!fTree->SelectedSession(path, title)) return;

	// Current name: from the open tab if there is one, else the file.
	std::string current;
	ChatTabView* openTab = nullptr;
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab && tab->Session() && tab->Session()->SessionPath() == path) {
				openTab = tab;
				current = tab->Session()->Person();
			}
		}
	}
	if (current.empty()) {
		for (const session::SessionInfo& s : session::List())
			if (s.path == path) { current = s.person; break; }
	}

	RenameModal* modal = new RenameModal(current, "Rename Person",
	                                     "Name:", "Rename");
	std::string name = modal->Go();   // self-quits
	while (!name.empty() && (name.front() == ' ' || name.front() == '\t'))
		name.erase(name.begin());
	while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
		name.pop_back();
	if (name.empty() || name == current) return;

	// Refuse, don't warn: a duplicate would silently reroute Ask/Assign to
	// whichever of the two happens to be found first. Renaming a person's
	// own name (a case change, say) is fine — the check skips their file.
	session::SessionInfo holder;
	if (_PersonNameTaken(name, path, &holder)) {
		std::string who = "\"" + holder.person + "\"";
		if (!holder.role.empty()) {
			const agents::Agent* a = _Agents()->Find(holder.role);
			who += " (" + ((a && !a->title.empty()) ? a->title : holder.role) + ")";
		}
		BAlert* a = new BAlert("Rename Person",
			("There is already a " + who + " on this team. "
			 "Names route requests to people, so each must be unique — "
			 "pick another.").c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
		return;
	}

	// The team file is where the name is read from (tree, Ask, board), so
	// it is written first and its failure is the one that counts; the
	// session file's own attribute is a mirror kept for old readers.
	if (!team::SetName(fProjectDir, path, name)) {
		BAlert* a = new BAlert("Rename Person",
			("Could not rename them in " + team::Path(fProjectDir)
			 + ": this conversation is not on the team file, or the "
			 "file could not be written.").c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
		return;
	}
	session::SetPerson(path, name);
	if (openTab != nullptr && openTab->Session() != nullptr) {
		openTab->Session()->SetPerson(name);
		fTabView->RefreshTabLabels();
	}
	_RefreshSessionList();
}

void ChatWindow::_ChoosePersonPicture()
{
	if (fTree == nullptr) return;
	std::string path, title;
	if (!fTree->SelectedSession(path, title)) return;
	// The picker owns itself: it posts MSG_AVATAR_PICKED (or
	// MSG_PERSON_PICTURE_FILE) here with the session path and quits.
	(new AvatarPicker(this, path))->Show();
}

void ChatWindow::_ChoosePersonPictureFile(const std::string& sessionPath)
{
	// The reply carries the session path, so the pick is bound to the
	// person it was opened for even if the selection moves meanwhile.
	BMessage* reply = new BMessage(gui::MSG_PERSON_PICTURE_PICKED);
	reply->AddString("session", sessionPath.c_str());
	BFilePanel* panel = new BFilePanel(B_OPEN_PANEL, new BMessenger(this),
	                                   nullptr, B_FILE_NODE, false, reply);
	panel->SetButtonLabel(B_DEFAULT_BUTTON, "Use as picture");
	panel->Show();
}

void ChatWindow::_AvatarPicked(const BMessage* msg)
{
	const char* session = nullptr;
	if (msg->FindString("session", &session) != B_OK || !session || !session[0])
		return;
	int32 pool = -1;
	const char* file = nullptr;
	bool clear = false;
	bool ok = false;
	if (msg->FindInt32("pool", &pool) == B_OK)
		ok = avatar::SetPoolFace(session, pool);
	else if (msg->FindString("file", &file) == B_OK && file)
		ok = avatar::SetPicture(session, file);
	else if (msg->FindBool("clear", &clear) == B_OK && clear)
		ok = avatar::ClearPicture(session);
	if (ok) {
		_ReloadTabAvatar(session);
		_RefreshSessionList();
	}
}


// Tell the tab showing `sessionPath` to re-read the face. The tree and the
// tab strip are rebuilt wholesale by _RefreshSessionList, but the identity
// bar is not — it only reloads when told, because nothing it keys off has
// changed.
void ChatWindow::_ReloadTabAvatar(const std::string& sessionPath)
{
	if (fTabView == nullptr || sessionPath.empty()) return;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
		ChatTabView* tab = fTabView->TabAt(i);
		if (tab != nullptr && tab->Session() != nullptr
		    && tab->Session()->SessionPath() == sessionPath) {
			tab->ReloadAvatar();
			return;
		}
	}
}

void ChatWindow::_PersonPicturePicked(const BMessage* msg)
{
	entry_ref ref;
	const char* sessionPath = nullptr;
	if (msg->FindRef("refs", &ref) != B_OK
	    || msg->FindString("session", &sessionPath) != B_OK || !sessionPath)
		return;
	BEntry entry(&ref);
	BPath  image;
	if (!entry.Exists() || entry.GetPath(&image) != B_OK) return;

	if (!avatar::SetPicture(sessionPath, image.Path())) {
		BAlert* bad = new BAlert("Picture",
		    "That file could not be read as an image.",
		    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		bad->Go();
		return;
	}
	_ReloadTabAvatar(sessionPath);
	_RefreshSessionList();
}

void ChatWindow::_ClearPersonPicture()
{
	if (fTree == nullptr) return;
	std::string path, title;
	if (!fTree->SelectedSession(path, title)) return;
	if (avatar::ClearPicture(path)) {
		_ReloadTabAvatar(path);
		_RefreshSessionList();
	}
}

// ---------------------------------------------------------------------------
// Roles
// ---------------------------------------------------------------------------

// The team's role names, for the Settings picker. Reads the registry as
// last loaded by _RefreshSessionList (this window's project).
// This window's roles, loaded on first use. _RefreshSessionList() reloads
// it whenever the tree is rebuilt; this covers anything that asks earlier
// (the window is constructed before its first refresh).
agents::RegistryPtr ChatWindow::_Agents() const
{
	if (!fAgents) {
		const_cast<ChatWindow*>(this)->fAgents =
			agents::ForProject(paths::ProjectAgentsDir(fProjectDir));
	}
	return fAgents;
}


// Index of the tab currently in front, or -1.
int32 ChatWindow::_FrontTabIndex() const
{
	if (fTabView == nullptr) return -1;
	// Compared as content views rather than as ChatTabView*. With the
	// board tab in front FrontTab() answers null, and comparing that null
	// against TabAt(i) would match the first tab that is not a
	// conversation instead of the one actually showing.
	BView* const front = fTabView->FrontContent();
	if (front == nullptr) return -1;
	for (int32 i = 0; i < fTabView->CountTabs(); ++i)
		if (fTabView->ContentAt(i) == front) return i;
	return -1;
}


// Ask the application for a window on `projectDir`. Window creation
// belongs to the app, so this is a request, not a construction — the same
// reason File ▸ New Window targets be_app.
//
// An already-open window on that project is brought forward instead of
// opening a second one: a window is a project, so two windows on one
// project are two views of the same thing, and the user almost always
// meant "show me that project".
void ChatWindow::_OpenProjectInNewWindow(const std::string& projectDir)
{
	if (projectDir.empty() || be_app == nullptr) return;

	guiprefs::NoteRecentProject(projectDir);

	if (be_app->Lock()) {
		for (int32 i = 0; i < be_app->CountWindows(); ++i) {
			ChatWindow* win = dynamic_cast<ChatWindow*>(be_app->WindowAt(i));
			if (win == nullptr || win == this) continue;
			bool match = false;
			if (win->LockWithTimeout(50000) == B_OK) {
				match = (win->fProjectDir == projectDir);
				win->Unlock();
			}
			if (match) {
				be_app->Unlock();
				win->Activate(true);
				return;
			}
		}
		be_app->Unlock();
	}

	BMessage open(gui::MSG_NEW_WINDOW);
	open.AddString("project_dir", projectDir.c_str());
	be_app->PostMessage(&open);
}


// Rebuild the Open Recent submenu from the preferences file. Cheap enough
// to redo whenever the list can have changed rather than tracking deltas.
void ChatWindow::_RefreshRecentMenu()
{
	if (fRecentMenu == nullptr) return;

	while (BMenuItem* item = fRecentMenu->RemoveItem((int32)0))
		delete item;

	const std::vector<std::string> recent =
		guiprefs::RecentProjects(guiprefs::LoadFile());

	if (recent.empty()) {
		BMenuItem* none = new BMenuItem("(no recent projects)", nullptr);
		none->SetEnabled(false);
		fRecentMenu->AddItem(none);
		return;
	}

	for (const std::string& path : recent) {
		// The leaf identifies the project; the full path is often wider
		// than a menu should be. It stays in the message either way.
		BMessage* msg = new BMessage(gui::MSG_OPEN_RECENT);
		msg->AddString("path", path.c_str());
		const std::string leaf = paths::Leaf(path);
		BMenuItem* item =
			new BMenuItem((leaf.empty() ? path : leaf).c_str(), msg);
		item->SetTarget(this);
		fRecentMenu->AddItem(item);
	}
}


// Drop a project from the recent list — used when opening one finds it
// gone, so the menu corrects itself rather than offering it again.
void ChatWindow::_ForgetRecentProject(const std::string& path)
{
	BMessage file = guiprefs::LoadFile();
	std::vector<std::string> recent = guiprefs::RecentProjects(file);
	recent.erase(std::remove(recent.begin(), recent.end(), path),
	             recent.end());

	file.RemoveName("recent_project");
	for (const std::string& p : recent) file.AddString("recent_project", p.c_str());
	guiprefs::WriteFile(file);
	_RefreshRecentMenu();
}


// Arm the node-monitor watches for this window's project.
//
// Called from _RefreshSessionList(), which is both where the tree is
// rebuilt and where the set of files worth watching can have changed (a
// new role file, a deleted task). Re-arming is a wholesale replacement,
// so it is safe to call as often as the tree is built.
void ChatWindow::_RearmWatches()
{
	if (!fWatcher)
		fWatcher = std::make_unique<watch::Watcher>(BMessenger(this));

	// Session store: directory level only. It can hold thousands of
	// conversations, and a session's own edits already refresh the tree
	// through the turn path. What matters here is one appearing or
	// disappearing — which is what a CLI run in the same project does.
	const std::vector<std::string> dirsOnly = { paths::SessionsDir() };

	// Roles and board tasks are few, and their *contents* are what the
	// tree shows — a rewritten prompt or a changed claude:status leaves
	// the directory listing identical — so these are watched per file.
	std::vector<std::string> withFiles = { paths::UserAgentsDir() };
	if (!fProjectDir.empty()) {
		withFiles.push_back(paths::ProjectAgentsDir(fProjectDir));
		withFiles.push_back(board::Dir(fProjectDir));
		// <project>/.claude itself, for the team file: hand-editing who
		// is on the team must show in the tree like any other change.
		const std::string teamFile = team::Path(fProjectDir);
		withFiles.push_back(teamFile.substr(0, teamFile.rfind('/')));
	}

	// Skills. A skill is a DIRECTORY holding SKILL.md, so watching the
	// skills root alone would see skills appear and vanish but never one
	// edited in place — its file is a level down. Each skill directory is
	// therefore watched with its files too. Skills number in the tens.
	std::vector<std::string> skillRoots = { paths::UserSkillsDir() };
	if (!fProjectDir.empty())
		skillRoots.push_back(skills::SkillsDirFor(fProjectDir));
	for (const std::string& root : skillRoots) {
		withFiles.push_back(root);
		if (DIR* d = opendir(root.c_str())) {
			while (const dirent* e = readdir(d)) {
				const std::string name = e->d_name;
				if (name == "." || name == ".." || name[0] == '.') continue;
				const std::string sub = root + "/" + name;
				struct stat st;
				if (stat(sub.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
					withFiles.push_back(sub);
			}
			closedir(d);
		}
	}

	fWatcher->Watch(dirsOnly, withFiles);
}


// Coalesce a burst of node-monitor messages into a single rebuild. A save
// typically produces several (entry created, stat changed, attributes
// written); rebuilding per message would stutter the UI for no gain.
void ChatWindow::_ScheduleTreeRefresh()
{
	if (fRefreshRunner) return;   // already pending; let it fire

	BMessage refresh(gui::MSG_TREE_REFRESH);
	fRefreshRunner = std::make_unique<BMessageRunner>(
	    BMessenger(this), &refresh, kTreeRefreshDelay, 1);
}


std::vector<std::string> ChatWindow::_RoleNames() const
{
	std::vector<std::string> names;
	for (const agents::Agent& a : _Agents()->All())
		names.push_back(a.name);
	return names;
}

// The Model menu's ids, so every picker offers exactly what the menu
// does — the live fetch when it has landed, the fallback list before.
std::vector<std::string> ChatWindow::_ModelIds() const
{
	std::vector<std::string> ids;
	if (fModelMenu == nullptr) return ids;
	for (int32 i = 0; i < fModelMenu->CountItems(); ++i) {
		const BMenuItem* item = fModelMenu->ItemAt(i);
		const char* id = nullptr;
		if (item && item->Message()
		    && item->Message()->FindString("model", &id) == B_OK && id)
			ids.emplace_back(id);
	}
	return ids;
}

void ChatWindow::_NewRole()
{
	// The dialog owns itself: it posts MSG_ROLE_SAVE here and quits.
	(new RoleDialog(this, nullptr, fProjectDir, paths::UserAgentsDir(),
	                _ModelIds()))->Show();
}

void ChatWindow::_EditRole(const std::string& role)
{
	const agents::Agent* agent = _Agents()->Find(role);
	if (agent == nullptr) return;
	(new RoleDialog(this, agent, fProjectDir, paths::UserAgentsDir(),
	                _ModelIds()))->Show();
}

void ChatWindow::_DeleteRole(const std::string& role)
{
	const agents::Agent* agent = _Agents()->Find(role);
	if (agent == nullptr || agent->path.empty()) return;

	// People are never deleted with their role: they move to Unassigned
	// (the tree already files a session whose role is unknown there) and
	// keep their name, picture and transcript.
	const std::string text = "Delete the role \"" + role + "\"?\n\n"
		"People in it keep their conversations and move to Unassigned. "
		"The role's definition file is removed.";
	BAlert* confirm = new BAlert("Delete role", text.c_str(),
	    "Cancel", "Delete", nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	confirm->SetShortcut(0, B_ESCAPE);
	if (confirm->Go() != 1) return;

	if (agents::Delete(agent->path)) _RefreshSessionList();
}

void ChatWindow::_SaveRole(const BMessage* msg)
{
	auto str = [&](const char* key) {
		const char* v = nullptr;
		return (msg->FindString(key, &v) == B_OK && v) ? std::string(v)
		                                                : std::string();
	};
	agents::Agent agent;
	agent.name        = str("name");
	agent.title       = str("title");
	agent.description = str("description");
	agent.color       = str("color");
	agent.model       = str("model");
	agent.tools       = str("tools");
	agent.prompt      = str("prompt");
	const std::string dir      = str("dir");
	const std::string original = str("original_path");

	const std::string written = agents::Save(agent, dir);
	if (written.empty()) {
		BAlert* bad = new BAlert("Role",
		    ("Could not write the role to " + dir).c_str(),
		    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		bad->Go();
		return;
	}
	// The dialog locks id and location on edit, so this only fires if a
	// future change lets them move; kept so the old file cannot linger.
	// Remove the old file only when the save really moved the role. Compared
	// by identity, not by string: the same file can be spelled two ways
	// (a doubled or trailing slash, a relative path), and deleting the
	// "original" then deletes the file just written — the role vanishes
	// and everyone in it drops to Unassigned.
	if (!original.empty() && original != written) {
		struct stat a, b;
		const bool sameFile = stat(original.c_str(), &a) == 0
			&& stat(written.c_str(), &b) == 0
			&& a.st_dev == b.st_dev && a.st_ino == b.st_ino;
		if (!sameFile) agents::Delete(original);
	}
	_RefreshSessionList();
}

// ---------------------------------------------------------------------------
// Open / delete / rename
// ---------------------------------------------------------------------------

void ChatWindow::_LoadSelectedSession()
{
	if (fTree == nullptr) return;
	std::string path, title;
	// Opening is a single-session action. With several rows selected
	// (multi-select for Delete), don't guess — require exactly one.
	if (!fTree->SelectedSession(path, title)) return;
	_OpenSessionInTab(path, /*bringToFront=*/true);
}

// Open a saved session in a tab. Never overwrites the conversation in
// front: a tab already showing it is reused; a pristine front tab
// (nothing typed, nothing saved) is taken over rather than left as an
// orphan; otherwise a new tab is opened. With bringToFront false — a
// colleague opened by Ask — the tab is created behind the current one so
// the user is not yanked away from the conversation they are watching.
void ChatWindow::_OpenSessionInTab(const std::string& path, bool bringToFront)
{
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab && tab->Session() && tab->Session()->SessionPath() == path) {
				if (bringToFront) fTabView->SelectTabAt(i);
				return;
			}
		}
	}
	ChatTabView* front = _Tab();
	const bool frontIsPristine = front != nullptr && front->Session() != nullptr
		&& front->Session()->SessionPath().empty()
		&& front->Session()->Messages().empty();

	// Where to return to if this must not steal the front. Resolved by
	// content view (see _FrontTabIndex): the board tab makes FrontTab()
	// null, which would otherwise match the wrong tab here.
	int32 previous = -1;
	if (!bringToFront)
		previous = _FrontTabIndex();

	ChatTabView* target = front;
	if (!frontIsPristine) {
		_NewTab();
		target = _Tab();
	}
	// LoadSession replays the conversation into the tab's transcript and
	// sets the session path; the tab posts MSG_TAB_STATE so this window
	// resyncs its title, settings dialog and model checkmark.
	if (target != nullptr) target->LoadSession(path);

	if (!bringToFront && previous >= 0 && fTabView != nullptr)
		fTabView->SelectTabAt(previous);
}

void ChatWindow::_DeleteSelectedSession()
{
	if (fTree == nullptr) return;
	const std::vector<std::string> paths = fTree->SelectedPaths();
	if (paths.empty()) return;

	// Confirm, with the count when more than one is selected.
	std::string msg = (paths.size() == 1)
		? "Delete this saved session? This cannot be undone."
		: "Delete " + std::to_string(paths.size())
		  + " saved sessions? This cannot be undone.";
	BAlert* confirm = new BAlert("Delete sessions", msg.c_str(),
	    "Cancel", "Delete", nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	confirm->SetShortcut(0, B_ESCAPE);
	if (confirm->Go() != 1) return;   // 0 = Cancel

	for (const std::string& path : paths) {
		if (!session::Delete(path)) continue;
		// A deleted person leaves the team with their conversation. Left
		// in the team file they would be a ghost: gone from the tree (no
		// file to list) yet still offered to Ask and Assign, which then
		// fail on the missing file. No-op for a plain chat.
		team::Remove(fProjectDir, path);
		// A deleted session may be open in ANY tab, not only the front
		// one. Detach each so the next save makes a fresh file rather
		// than resurrecting the one just deleted.
		if (fTabView != nullptr) {
			for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
				ChatTabView* tab = fTabView->TabAt(i);
				if (tab && tab->Session() && tab->Session()->SessionPath() == path)
					tab->Session()->SetSessionPath("");
			}
		} else if (_Session() && _Session()->SessionPath() == path) {
			_Session()->SetSessionPath("");
		}
	}
	_RefreshSessionList();
}

void ChatWindow::_RenameSelectedSession()
{
	if (fTree == nullptr) return;
	std::string itemPath, current;
	// Rename is a single-row action — require exactly one selection.
	if (!fTree->SelectedSession(itemPath, current)) return;

	RenameModal* modal = new RenameModal(current);
	const std::string entered = modal->Go();   // self-quits

	// Trim whitespace; empty / unchanged → no-op.
	std::string name = entered;
	while (!name.empty() && (name.front() == ' ' || name.front() == '\t'))
		name.erase(name.begin());
	while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
		name.pop_back();
	if (name.empty() || name == current) return;

	if (session::Rename(itemPath, name)) {
		// If the renamed session is open in a tab, keep that session's
		// topic in sync so its next auto-save doesn't overwrite the new
		// title — and the tab label follows via RefreshTabLabels.
		if (fTabView != nullptr) {
			for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
				ChatTabView* tab = fTabView->TabAt(i);
				if (tab && tab->Session() && tab->Session()->SessionPath() == itemPath)
					tab->Session()->SetTopic(name);
			}
			fTabView->RefreshTabLabels();
		}
		_RefreshSessionList();
	}
}


// ---------------------------------------------------------------------------
// Board
// ---------------------------------------------------------------------------

// The task paths an action should apply to, as named in the message.
//
// The board window is the only surface that drives these actions now
// that the tree no longer lists tasks, and it always attaches the paths
// it means. Nothing is inferred from a selection elsewhere: an action
// with no path is not a request to guess.
std::vector<std::string> ChatWindow::_TaskPathsFrom(const BMessage* msg) const
{
	std::vector<std::string> paths;
	if (msg == nullptr) return paths;
	const char* p = nullptr;
	for (int32 i = 0; msg->FindString("path", i, &p) == B_OK; ++i)
		if (p != nullptr && p[0] != '\0') paths.emplace_back(p);
	return paths;
}


// Cmd-Shift-T / View ▸ Tech Lead: the lead's conversation, by key.
//
// Resolved through the team file by ROLE, not by name: whoever holds the
// tech-lead seat answers, and a renamed or replaced lead keeps the
// shortcut working. Matches the role id "tech-lead" first (the same spine
// the input-by-default rule keys on), then any role whose TITLE reads
// "tech lead" — a project with a tailored role file should not lose the
// key over a spelling.
void ChatWindow::_ShowTechLead()
{
	const std::vector<team::Member> members = team::Load(fProjectDir);
	const agents::RegistryPtr registry = _Agents();
	auto titled = [&](const std::string& role) {
		const agents::Agent* a = registry ? registry->Find(role) : nullptr;
		std::string s = (a != nullptr && !a->title.empty()) ? a->title : role;
		for (char& c : s)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return s;
	};
	const team::Member* lead = nullptr;
	for (const team::Member& m : members)
		if (m.role == "tech-lead") { lead = &m; break; }
	if (lead == nullptr) {
		for (const team::Member& m : members) {
			const std::string t = titled(m.role);
			if (t == "tech lead" || t == "tech-lead") { lead = &m; break; }
		}
	}
	if (lead == nullptr) {
		BAlert* a = new BAlert("Tech Lead",
			"This team has no tech lead. Add one in the sidebar — a "
			"person in the tech-lead role — and Cmd-Shift-T will reach "
			"them.",
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
		a->Go();
		return;
	}
	const std::string path = team::SessionPath(*lead);
	if (path.empty()) {
		BAlert* a = new BAlert("Tech Lead",
			(lead->name + " has no conversation yet — open them once "
			 "from the sidebar and the shortcut will find them.").c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
		a->Go();
		return;
	}
	_OpenSessionInTab(path, /*bringToFront=*/true);
}


// Pause the named cards. A running one has its turn cancelled — the
// thread notices at the next stream chunk and _TaskFinished routes the
// card back to To do; one that is merely sitting in Doing (Assign's,
// user-driven) is parked immediately. Either way the card is re-runnable
// and nothing is recorded against it.
void ChatWindow::_PauseTasks(const BMessage* msg)
{
	bool parked = false;
	for (const std::string& path : _TaskPathsFrom(msg)) {
		if (fRunningTasks.count(path)) {
			fPausedTasks.insert(path);
			if (auto it = fTaskCancels.find(path);
					it != fTaskCancels.end() && it->second)
				it->second->store(true);
			continue;   // _TaskFinished finishes the job
		}
		board::Task task;
		if (board::Read(path, task)
		    && task.status == board::Status::Doing) {
			board::SetStatus(path, board::Status::Todo);
			parked = true;
		}
	}
	if (parked) _RefreshSessionList();
}


void ChatWindow::_RunSelectedTasks(const BMessage* msg)
{
	for (const std::string& path : _TaskPathsFrom(msg))
		_RunTask(path);
}

// Run one task: a delegated turn in the assignee's tab, on its own
// thread so the window stays responsive and several tasks can run at
// once (each in a different person). The assignee is opened on demand
// like Ask does. The result comes back as MSG_TASK_FINISHED.
bool ChatWindow::_RunTask(const std::string& path, bool quiet)
{
	if (fRunningTasks.count(path)) return false;
	board::Task task;
	if (!board::Read(path, task) || task.status == board::Status::Done)
		return false;

	// Find or open the assignee, and CLAIM them before anything else: the
	// turn runs on a detached thread, and the claim is what stops their
	// tab being closed under it. Resolved through the team file to a
	// session file, not by scanning live tabs for a name — a live name can
	// be stale, and can belong to another project's window.
	// Empty assignee = the front tab (the one you are looking at).
	ChatSession* target = nullptr;
	bool busy = false;
	if (!task.assignee.empty()) {
		const std::vector<team::Member> members = team::Load(fProjectDir);
		const agents::RegistryPtr registry = _Agents();
		auto titleOf = [&](const std::string& role) {
			const agents::Agent* a = registry ? registry->Find(role) : nullptr;
			return (a && !a->title.empty()) ? a->title : role;
		};
		for (size_t i : team::Match(members, task.assignee, titleOf)) {
			const std::string sessionPath = team::SessionPath(members[i]);
			if (sessionPath.empty()) continue;
			bool thisBusy = false;
			target = ChatSession::ClaimLive(sessionPath, &thisBusy);
			if (target == nullptr && !thisBusy
			    && access(sessionPath.c_str(), F_OK) == 0) {
				// Not open anywhere: open it here (synchronously — the
				// tab loads the file on this thread) and claim it.
				_OpenSessionInTab(sessionPath, /*bringToFront=*/false);
				target = ChatSession::ClaimLive(sessionPath, &thisBusy);
			}
			if (target != nullptr) break;
			busy = busy || thisBusy;
		}
	} else if (_Session() != nullptr) {
		target = _Session();
		busy = !target->Claim();
		if (busy) target = nullptr;
	}
	if (target == nullptr) {
		if (!quiet) {
			const std::string text = busy
				? (task.assignee.empty() ? std::string("This conversation")
				                         : task.assignee)
				  + " is busy; try again when their turn ends."
				: "Nobody on the team is called \"" + task.assignee
				  + "\", or their conversation file is missing.";
			BAlert* a = new BAlert("Board", text.c_str(),
				"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			a->Go();
		}
		return false;
	}

	fRunningTasks[path] = { system_time(), 0 };
	// The cancel flag Pause reaches for. Shared: the turn's thread keeps
	// it alive even if the window erases its entry first.
	auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
	fTaskCancels[path] = cancelFlag;
	// Already Doing when a drop into In progress is what started this;
	// rewriting it would touch the file and set the node monitor off for
	// a change that did not happen.
	if (task.status != board::Status::Doing)
		board::SetStatus(path, board::Status::Doing);
	_RefreshSessionList();

	const std::string from = task.from.empty() ? "the board" : task.from;
	const std::string request = "Task from the board:\n\n" + task.request
		+ "\n\nDo it now, with your tools. Reply with what you did and what "
		  "is left, briefly: your reply becomes the task's record.";
	BMessenger me(this);
	// Detached: the thread owns nothing the window frees. The target
	// session cannot be closed meanwhile — it is claimed (above), so
	// Retire() refuses, and RunDelegatedTurn releases it when done.
	std::thread([target, from, request, path, me, cancelFlag]() {
		// The window holds the other end of this flag: Pause sets it and
		// the api layer aborts the stream at the next chunk.
		api::ScopedCancelFlag cancelScope(cancelFlag.get());
		std::string reply, error;
		const bool ok = target->RunDelegatedTurn(from, request, &reply, &error,
		                                        path, me);
		BMessage done(gui::MSG_TASK_FINISHED);
		done.AddString("path",   path.c_str());
		done.AddString("result", (ok ? reply : error).c_str());
		done.AddBool  ("ok",     ok);
		me.SendMessage(&done);
	}).detach();
	return true;
}

void ChatWindow::_TaskFinished(const BMessage* msg)
{
	const char* path = nullptr;
	const char* result = nullptr;
	bool ok = false;
	if (msg->FindString("path", &path) != B_OK || !path) return;
	msg->FindString("result", &result);
	msg->FindBool("ok", &ok);
	fRunningTasks.erase(path);
	fTaskCancels.erase(path);

	// A PAUSED task was stopped on purpose: back to To do, re-runnable,
	// with nothing recorded and nobody notified — a pause is not a
	// failure, and the poster hearing "could not do it" would read as
	// one. A job's run notes "paused", not "failed", for the same
	// reason.
	if (fPausedTasks.erase(path) > 0) {
		board::SetStatus(path, board::Status::Todo);
		if (auto it = fScheduledCards.find(path);
				it != fScheduledCards.end()) {
			schedule::NoteOutcome(it->second, "paused");
			fScheduledCards.erase(it);
			_FeedSchedule();
		}
		_RefreshSessionList();
		return;
	}

	// A card started by a scheduled job records its verdict against the
	// job, so the view can say how the last run ended rather than only
	// when it was.
	if (auto it = fScheduledCards.find(path); it != fScheduledCards.end()) {
		schedule::NoteOutcome(it->second, ok ? "ok" : "failed");
		// A failed JOB gets a desktop notification, unconditionally: the
		// whole point of a schedule is that nobody is watching, which is
		// exactly when a silent failure costs days. Success stays silent
		// — a nightly job that pings on every good night trains the user
		// to ignore it.
		if (!ok) {
			schedule::Job job;
			const std::string title = schedule::Read(it->second, job)
				? job.title : std::string("a scheduled job");
			notify::Send("Scheduled job failed",
				"\"" + title + "\" failed its run. The reply is on the "
				"board; the schedule view shows the job.");
		}
		fScheduledCards.erase(it);
		_FeedSchedule();
	}

	board::Task task;
	board::Read(path, task);
	if (ok) {
		board::SetDone(path, result ? result : "");
	} else {
		board::SetStatus(path, board::Status::Blocked);
	}

	// Deliver to whoever posted it, if they are open in THIS window: they
	// hear on their next turn rather than being interrupted now. Looked up
	// through this project's team file and this window's own tabs — a
	// same-named person in another project's window is somebody else, and
	// their notes are drained on that window's thread, not this one.
	if (!task.from.empty() && fTabView != nullptr) {
		std::string posterPath;
		for (const team::Member& m : team::Load(fProjectDir)) {
			std::string a = m.name, b = task.from;
			for (char& c : a) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			for (char& c : b) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if (a == b) { posterPath = team::SessionPath(m); break; }
		}
		ChatSession* poster = nullptr;
		for (int32 i = 0; !posterPath.empty() && i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab && tab->Session() && tab->Session()->SessionPath() == posterPath)
				poster = tab->Session();
		}
		if (poster != nullptr) {
			std::string note = (task.assignee.empty() ? "Someone" : task.assignee)
				+ (ok ? " finished \"" : " could not do \"") + task.title + "\": "
				+ (result ? result : "");
			if (note.size() > 1200) { note.resize(1197); note += "\xE2\x80\xA6"; }
			poster->AddNote(note);
		}
	}
	_RefreshSessionList();
}

void ChatWindow::_MarkSelectedTasks(bool done, const BMessage* msg)
{
	for (const std::string& path : _TaskPathsFrom(msg)) {
		if (fRunningTasks.count(path)) continue;
		if (done) board::SetDone(path, "(marked done by hand)");
		else      board::SetStatus(path, board::Status::Todo);
	}
	_RefreshSessionList();
}

void ChatWindow::_DeleteSelectedTasks(const BMessage* request)
{
	const std::vector<std::string> paths = _TaskPathsFrom(request);
	if (paths.empty()) return;
	std::string msg = (paths.size() == 1)
		? "Delete this task from the board?"
		: "Delete " + std::to_string(paths.size()) + " tasks from the board?";
	BAlert* confirm = new BAlert("Delete tasks", msg.c_str(),
	    "Cancel", "Delete", nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	confirm->SetShortcut(0, B_ESCAPE);
	if (confirm->Go() != 1) return;
	for (const std::string& path : paths)
		if (!fRunningTasks.count(path)) board::Delete(path);
	_RefreshSessionList();
}

// Right-click a person > Assign task…: the user posts a task by hand.
// From is empty — it is the user's, and nobody needs delivering to.
void ChatWindow::_NewTaskFor(const std::string& person)
{
	if (fProjectDir.empty()) {
		BAlert* a = new BAlert("Board",
			"Set a project directory first (File \xE2\x96\xB8 Project Directory\xE2\x80\xA6); "
			"the board lives in it.",
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
		return;
	}
	RenameModal* modal = new RenameModal("", ("Task for " + person).c_str(),
	                                     "Task:", "Post");
	const std::string text = modal->Go();
	if (text.find_first_not_of(" \t\n") == std::string::npos) return;
	if (!board::Post(fProjectDir, text, person, std::string()).empty()) {
		_RefreshSessionList();
		// Tasks are not in the tree, so the board is where the new task
		// becomes visible. Without this, posting one looks like nothing
		// happened.
		_ShowBoardTab();
	}
}
