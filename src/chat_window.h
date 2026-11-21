#ifndef HAIKU_CLAUDE_CLI_CHAT_WINDOW_H
#define HAIKU_CLAUDE_CLI_CHAT_WINDOW_H

#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <Button.h>
#include <Bitmap.h>
#include <GroupView.h>
#include <ListView.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <Messenger.h>
#include <Layout.h>
#include <LayoutUtils.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <Slider.h>
#include <StringView.h>
#include <TextControl.h>
#include <TextView.h>
#include <View.h>
#include <Window.h>

#include <nlohmann/json.hpp>

#include "agents.h"
#include "activity_window.h"
#include "board_window.h"
#include "docs_view.h"
#include "reports_window.h"
#include "schedule.h"
#include "schedule_window.h"
#include "usage_view.h"
#include "dir_watch.h"
#include "bench.h"
#include "chat_session.h"
#include "chat_tab_view.h"
#include "gtab/GTabView.h"
#include "code_styler.h"
#include "config.h"
#include "gui_sink.h"
#include "md_renderer.h"
#include "tool_bar.h"

namespace session { struct SessionInfo; }

class BFilePanel;
class BSplitView;
class ProjectTreeView;

namespace telegram { class RemoteControl; }

// Additional MSG_ codes beyond those in gui_sink.h live in gui_messages.h,
// included here so existing users of "chat_window.h" still see them.
#include "gui_messages.h"

// The custom chat views (InputView, InputContainer, ChatTextView, TokenBar,
// WelcomeView) are declared in gui_views.h (extracted). Included so
// ChatWindow's members and construction sites keep compiling.
#include "gui_views.h"


// ─────────────────────────────────────────────────────────────────────────────
// SettingsDialog is declared in settings_dialog.h (extracted). Included here
// so ChatWindow's fSettings member and construction site keep compiling.
#include "settings_dialog.h"


// ─────────────────────────────────────────────────────────────────────────────
// ClaudeTabView — GTabView subclass hosting one ChatTabView per session.
//
// Its only current job is the auto-hiding tab bar: the strip is hidden while
// a single tab is open (matching Haiku's Terminal and WebPositive's "Show
// tabs if only one page is open"), so a one-tab window looks exactly like the
// pre-tabs window. See docs/TABS_PLAN.md §5.
//
// The affinity is the owning window pointer, which means tabs cannot yet be
// dragged BETWEEN windows — that is phase 6, and needs per-tab state to
// travel with the view. Within a window, reordering already works.
// ─────────────────────────────────────────────────────────────────────────────
class ClaudeTabView : public GTabView {
public:
	ClaudeTabView(const char* name, BWindow* owner);

	// Every tab is a ClaudeTab, so it can wear a face.
	GTab* CreateTabView(const char* label) override;

	// The tab whose card is currently showing, or null before the first
	// tab exists. Derived from the BCardView rather than cached: a stale
	// front-tab pointer would silently address the wrong conversation.
	ChatTabView* FrontTab() const;

	// The front tab's content view whatever kind it is. FrontTab() casts
	// and so answers null for the board; this does not.
	BView* FrontContent() const;

	int32 CountTabs() const;

	// There is deliberately no DetachTab/AdoptTab pair. Moving a tab
	// between windows meant re-filing a conversation under another
	// project (a window IS a project, §12.1), which this app does not do
	// — see the note in ChatWindow::_BuildMenuBar. Tabs are reordered
	// within their window and never leave it.

	// The content view of tab `index`, for iterating every tab (e.g. to
	// join all workers on window close).
	ChatTabView* TabAt(int32 index) const;

	// The content view of tab `index` whatever it is — a conversation, the
	// board, anything added later. TabAt() deliberately returns null for a
	// tab that is not a conversation, which is what keeps the chat chrome
	// inert rather than unsafe; this is the accessor for code that wants
	// the tab regardless of kind.
	BView* ContentAt(int32 index) const;

	// Re-derive every tab's label from its OWN session.
	//
	// Deliberately not "set the front tab's label to this string": the
	// caller would have to work out the front tab separately, and the
	// selected GTab and the card view's visible item can disagree while a
	// tab is being added or removed. Pairing each GTab with its own view
	// through fTabViews makes a mismatch impossible.
	void RefreshTabLabels();

	// Set one tab's label directly. RefreshTabLabels derives a
	// conversation's label from its session and skips everything else, so
	// a tab that is not a conversation needs its label set explicitly —
	// the activity feed's, which carries the unread count.
	void SetTabLabelAt(int32 index, const char* label);

	// Unread board messages per person, mirrored onto the tabs so a
	// person's tab and their sidebar row say the same thing. Stored here
	// rather than read from the window, because RefreshTabLabels is the
	// strip's own pass and runs from several places.
	void SetUnreadByPerson(const std::map<std::string, int>& unread);

	// Keep the strip's activity dots honest: mark each conversation tab
	// busy or idle from its session, and run the breathing tick while any
	// is busy. Called from RefreshTabLabels and from every tick, so a
	// turn ending stops the animation within a beat even if nothing else
	// refreshes the strip.
	void UpdateBusyTabs();

	// Bring tab `index` to the front (Cmd-1..8). Out-of-range is ignored.

	void SelectTabAt(int32 index);

	// Bring the last tab to the front (Cmd-9, browser convention).
	void SelectLastTab();

	// Close the front tab, joining its worker first (_CloseTab). When it
	// is the last tab the WINDOW closes instead, with the tab left in
	// place — see _CloseTab. Wraps the protected DestroyTabAndView.
	void CloseFrontTab();
	void CloseTabAt(int32 index);   // same path as a tab's close button

	// App-global preference (docs/TABS_PLAN.md §5.5). When true the bar is
	// shown even at one tab. Applied live, as WebPositive does.
	void SetAlwaysShowTabBar(bool on);

	// How many tabs "Close Inactive Tabs" would actually close if `keep`
	// were the active one: inactive CONVERSATIONS, excluding view tabs.
	// Public because ClaudeTab's context menu uses it to decide whether to
	// offer the item at all — an item that cannot do anything is worse
	// than one that is not there.
	int32 CountInactiveConversations(GTab* keep) const;

	// True when `tab` is a conversation rather than a view (board,
	// activity, reports, schedule).
	bool IsConversationTab(GTab* tab) const;

	// Re-runs the strip's shift/visibility pass after the layout has
	// settled. Posted to self, never called inline — see the comment in
	// _UpdateTabBarVisibility.
	void MessageReceived(BMessage* msg) override;
	bool AlwaysShowTabBar() const { return fAlwaysShowTabBar; }

protected:
	void OnTabAdded(GTab* tab, BView* view) override;
	void OnTabRemoved(GTab* tab) override;
	void OnTabSelected(GTab* tab) override;

private:
	void _UpdateTabBarVisibility();

	// The one place a user-initiated close goes through (Cmd-W, a tab's
	// close button, CloseTabAt). At one tab it posts B_QUIT_REQUESTED and
	// leaves the tab alone; otherwise it destroys the tab.
	void _CloseTab(GTab* tab);

	// Close every tab but `keep` — the strip's "Close Inactive Tabs".
	// Deliberately not a loop over _CloseTab: that one alerts per refusal,
	// which would stack a dialog per busy tab, and its last-tab rule would
	// quit the window — neither is right when one tab is being kept by
	// construction.
	void _CloseInactiveTabs(GTab* keep);
	bool fAlwaysShowTabBar = false;

	std::map<std::string, int> fUnreadByPerson;

	// GTab -> its content view. OnTabRemoved only receives the GTab, and by
	// then the view has been detached, so the association has to be
	// recorded when the tab is added. Needed to join a closing tab's worker
	// before GTabView deletes the view out from under it.
	std::map<GTab*, ChatTabView*> fTabViews;

	// Every tab's content view, conversations AND the project's views.
	// fTabViews above holds only conversations, so it cannot answer "what
	// does this view tab hold" — and deriving that from the container index
	// instead would depend on the tab order and the card order never
	// drifting apart, which is precisely what a reorder puts in doubt. A
	// glyph landing on the wrong tab is worse than no glyph, so the
	// association is kept explicitly.
	std::map<GTab*, BView*> fTabContent;

	// The breathing tick for the activity dots. Alive only while some
	// tab's turn is running; UpdateBusyTabs owns the lifecycle.
	std::unique_ptr<BMessageRunner> fPulseRunner;
};


// ─────────────────────────────────────────────────────────────────────────────
// ChatWindow — the main application window.
//
// Layout (simplified):
//
//   ┌──────────────────────────────────┐
//   │  [output BTextView + scrollbar]  │
//   │                                  │
//   ├──────────────────────────────────┤
//   │  [token bar 14px]                │
//   ├──────────────────────────────────┤
//   │  [spinner] [input BTextView]  [Send  ]
//   │                               [Clear ]
//   └──────────────────────────────────┘
//   (Settings opens as a separate dialog window via File ▸ Settings.
//    The model picker lives inside that dialog.)
//
// Worker thread and message protocol:
//   Worker calls api::SendWithTools with a GuiSink. The sink marshals
//   all events to the main thread via BMessenger::SendMessage (non-blocking).
//   AskPermission is the sole blocker (semaphore). MessageReceived on the
//   main thread mutates all views — the only thread-safe approach.
// ─────────────────────────────────────────────────────────────────────────────
class ChatWindow : public BWindow {
public:
	ChatWindow(const config::Auth& auth, const std::string& model,
	           int maxTokens, const std::string& systemPrompt,
	           int notifyMinSec = 5,
	           const std::string& workingDir = {},
	           const std::string& initialPrompt = {},
	           bool autoSend = false,
	           int32 prefsSlot = 0);
	~ChatWindow() override;

	// Rewrite the preferences file from every live window, optionally
	// omitting one that is closing. Static because the file describes the
	// whole layout: no single window can write it correctly alone.
	static void SaveAllWindowPrefs(ChatWindow* excluding);

	// Set while the application is tearing down, so individual windows do
	// not rewrite the layout as they close one by one — by the time the
	// last one went, the file would list no windows at all.
	static void SetAppQuitting(bool quitting) { sAppQuitting = quitting; }

	void MessageReceived(BMessage* msg) override;
	void _RefsReceived(BMessage* msg); // drag-drop / file open handler
	bool QuitRequested() override;
	void FrameResized(float w, float h) override;
	// Re-assert the window's size limits after the base class has shown the
	// window (and the layout has run its first pass). A window-level BLayout
	// otherwise clobbers the limits we set in _BuildLayout with the layout's
	// own computed MinSize, which is too wide and blocks shrinking.
	void Show() override;

private:
	// ── Layout ──────────────────────────────────────────────────────────────
	// Takes ownership of the conversation and hands it to the tab it
	// creates, before building anything that reads session state.
	void _BuildLayout(std::unique_ptr<ChatSession> session);
	void _BuildMenuBar();       // native BMenuBar (File / Edit / … / Help)
	void _PopulateModelMenu();
	void _RepositionOverlays();  // floating jump-to-bottom button

	// ── Fullscreen ──────────────────────────────────────────────────────────
	// View ▸ Fullscreen (Cmd-Enter), the same gesture Terminal uses: the
	// window takes the whole screen, loses its border and its menu bar,
	// and the same key puts it back exactly where it was.
	void _ToggleFullScreen();
	bool  fFullScreen = false;
	// The frame to come back to. Also what _BuildPrefsRecord saves while
	// fullscreen — saving the screen-sized frame would make the next
	// launch open screen-filling but bordered, i.e. neither state.
	BRect fRestoreFrame;

	// ── Chrome the window still owns ─────────────────────────────────────────
	// Everything to do with the transcript, the input box, the spinner and
	// the turn lifecycle now lives in ChatTabView; menu items and shortcuts
	// are forwarded to the front tab. What is left here is genuinely
	// window-scoped.
	// `reload` re-reads the skills from disk; pass false to only re-apply
	// the front tab's role scoping to what is already loaded.
	void _RefreshSkillMenu(bool reload = true);    // rebuild Tools > Skills from disk
	void _UpdateTitle();         // set window title from model + state
	void _SaveSession(const BMessage* msg = nullptr);  // save the tab named by "view", else front
	void _ShowDiagnostics();     // open the Help ▸ Diagnostics report window

	// App-wide default working directory (File ▸ Project Directory…).
	// Pushed into the front tab's session, which resolves it against any
	// per-session override via ChatSession::EffectiveWorkingDir().
	void _SetProjectDir(const std::string& dir);

	// ── Tab → window notifications ────────────────────────────────────────────
	void _SyncChromeToSession();            // MSG_TAB_STATE
	void _OnTabTurnDone(const BMessage* msg); // MSG_TAB_TURN_DONE

	// ── Session sidebar ────────────────────────────────────────────────────────
	void _ToggleSessionList();          // collapse/expand the project sidebar
	void _RefreshSessionList();         // rebuild the tree from session::List()
	void _ReloadTabAvatar(const std::string& sessionPath);
	void _SyncTreeOpenState();          // re-mark open/front tabs in the tree
	void _NewSessionInRole(const std::string& role); // tree: new person in a role
	// Is `name` already a person in this project (other than the session at
	// `exceptPath`)? Fills *holder with that session if so. Names route
	// Ask/Assign (FindByPersonOrRole), so they must be unique per project.
	bool _PersonNameTaken(const std::string& name, const std::string& exceptPath,
	                      session::SessionInfo* holder = nullptr) const;
	void _OpenSessionInTab(const std::string& path, bool bringToFront); // reuse/new tab
	// Board (chat_window_sessions.cpp): tasks are files under
	// <project>/.claude/board; running one is a delegated turn in the
	// assignee's tab on a worker thread, gated by the user pressing Run.
	std::vector<std::string> _TaskPathsFrom(const BMessage* msg) const;
	void _RunSelectedTasks(const BMessage* msg = nullptr);
	// `quiet` suppresses the "nobody is called X" / "X is busy" alerts.
	// Dragging a card is a gesture, not a command: it must not put up a
	// modal dialog, so a drop that cannot run simply does not.
	// True if a turn was actually started (in which case the caller need
	// not refresh — _RunTask has). False means nothing ran.
	bool _RunTask(const std::string& path, bool quiet = false);
	void _TaskFinished(const BMessage* msg);
	void _MarkSelectedTasks(bool done, const BMessage* msg = nullptr);
	void _DeleteSelectedTasks(const BMessage* msg = nullptr);
	void _NewTaskFor(const std::string& person);
	std::vector<std::string> _RoleNames() const;     // agents::All() names, for pickers

	// This window's role snapshot, loaded on first use. Always non-null,
	// so call sites can use it without a null check.
	agents::RegistryPtr _Agents() const;
	std::vector<std::string> _ModelIds() const;      // the Model menu's ids, for pickers
	void _NewRole();                                 // Role dialog, blank
	void _EditRole(const std::string& role);         // Role dialog on an existing one
	void _DeleteRole(const std::string& role);       // confirm, remove the file
	void _SaveRole(const BMessage* msg);             // MSG_ROLE_SAVE from the dialog
	void _RenamePerson();                            // selected person in the tree
	void _ChoosePersonPicture();                     // open the face picker for the selected person
	void _ChoosePersonPictureFile(const std::string& sessionPath); // file panel instead
	void _AvatarPicked(const BMessage* msg);         // picker's answer
	void _PersonPicturePicked(const BMessage* msg);  // file panel's answer
	void _ClearPersonPicture();                      // back to initials
	void _LoadSelectedSession();        // load the highlighted session
	void _DeleteSelectedSession();      // delete the highlighted session (confirm)
	void _RenameSelectedSession();      // rename the highlighted session (prompt)

	// ── Global GUI preferences (persist across launches) ───────────────────────
	void _LoadGuiPrefs();
	// This window's record for the preferences file.
	BMessage _BuildPrefsRecord();
	void     _CacheRecord(const BMessage& record);
	bool     _CachedRecord(BMessage& out) const;               // restore window frame / zoom / model
	void _SaveGuiPrefs();               // write current frame / zoom / model

	// ── Widgets ─────────────────────────────────────────────────────────────
	BMenuBar*      fMenuBar       = nullptr;  // native top menu bar
	BMenuItem*     fLudicrousItem = nullptr;  // Tools > Ludicrous Mode (checkmark)
	BMenuItem*     fPlanItem      = nullptr;  // Tools > Plan Mode (checkmark)
	BMenuItem*     fRemoteItem    = nullptr;  // Tools > Remote Control (checkmark)
	BMenu*         fSkillMenu    = nullptr;  // Tools > Skills (rebuilt on demand)
	BMenu*         fRecentMenu = nullptr;  // File ▸ Open Recent
	BMenuItem*     fCopyItem = nullptr;   // Edit ▸ Copy; greyed without a selection
	BMenuItem*     fInputItem     = nullptr;  // View > Input (checkmark)
	BMenuItem*     fFullScreenItem = nullptr; // View > Fullscreen (checkmark)
	BMenuItem*     fProjectDirItem = nullptr; // File > Project Directory…
	BMenuItem*     fTabBarItem    = nullptr;  // View > Always Show Tab Bar
	std::string    fProjectDir;               // app-wide default working dir

	// This window's roles: the user library plus <project>/.claude/agents.
	// A window is one project, so the team is per-window — it used to be a
	// process-wide vector, which meant two project windows each saw
	// whichever loaded last, and a refresh in one could reallocate the
	// vector under an in-flight turn in the other. Refreshed by
	// _RefreshSessionList(); never null after that, so _Agents() seeds it
	// on first use for anything that runs earlier.
	agents::RegistryPtr fAgents;

	// ── Live filesystem refresh ──────────────────────────────────────────
	// Watches the session store, both role directories and the board, so
	// the tree follows changes made outside this window: a role edited in
	// an editor, a conversation written by the CLI, a task restatused by
	// another window. Re-armed by _RefreshSessionList(), since rebuilding
	// the tree is also when the set of files to watch can have changed.
	std::unique_ptr<watch::Watcher> fWatcher;
	// One-shot debounce timer; non-null only while a refresh is pending.
	std::unique_ptr<BMessageRunner> fRefreshRunner;

	// The project's test benches (<project>/.claude/benches), probed on a
	// thread of its own. Created on first sight of a bench list; the list
	// is re-read with the tree, so editing the file (watched with the
	// team file) takes effect like any other project change.
	std::unique_ptr<bench::Monitor> fBenchMonitor;

	// Arm (or re-arm) the watches for the current project.
	// Open (or bring forward) a window for `projectDir`, and record it as
	// the most recent project.
	void _OpenProjectInNewWindow(const std::string& projectDir);
	int32 _FrontTabIndex() const;
	void _RefreshRecentMenu();
	void _ForgetRecentProject(const std::string& path);

	void _ToggleBoard();
	void _ShowBoardTab();
	// The board in a window of its own, so it can be watched beside a
	// conversation instead of covering it.
	void _ShowBoardInWindow();
	// The open board tab and its index, or null / -1. Derived by scanning,
	// never cached.
	board_ui::BoardView* _BoardTab(int32* indexOut = nullptr) const;
	void _FeedBoard();
	void _ToggleActivityWindow();
	void _ShowActivityWindow();
	// Activity ▸ Clear old…: archive finished conversations a week done,
	// after a confirm that states the count and that nothing is deleted.
	void _ClearOldActivity();
	// The feed in a window of its own.
	void _ShowActivityInWindow();
	// The open activity tab and its index, or null / -1. Never cached.
	activity_ui::ActivityView* _ActivityTab(int32* indexOut = nullptr) const;
	void _ToggleReports();
	void _ShowReportsTab();
	// The reports in a window of their own.
	void _ShowReportsInWindow();
	// The open reports tab and its index, or null / -1. Never cached.
	reports_ui::ReportsView* _ReportsTab(int32* indexOut = nullptr) const;
	// Re-read .claude/reports and push it at whichever surfaces are open.
	void _FeedReports();

	// The Docs view: the project's documentation (README, ROADMAP,
	// docs/*.md), read in place. NOT team-gated — a README exists
	// whenever the project does — so none of this is touched by
	// _SetTeamMode and all of it works in Simple mode.
	// Cmd +/−/0 for whatever the front tab holds: a conversation zooms
	// itself; the docs and reports views zoom their reading panes.
	void _ZoomFront(int delta);
	// Cmd-Shift-T: open (or bring forward) the tech lead's conversation
	// — the team member the user actually talks to. Alerts when the
	// team has no tech-lead seat.
	void _ShowTechLead();
	void _ToggleDocs();
	void _ShowDocsTab();
	void _ShowDocsInWindow();
	docs_ui::DocsView* _DocsTab(int32* indexOut = nullptr) const;
	// Re-scan the project's markdown and push it at whichever docs
	// surfaces are open.
	void _FeedDocs();

	// The Usage view: the account's consumption against Anthropic's rate
	// limits. NOT team-gated either — an account has an allowance whether
	// or not a team is in play — so _SetTeamMode leaves all of this alone.
	void _ToggleUsage();
	void _ShowUsageTab();
	void _ShowUsageInWindow();
	usage_ui::UsageView* _UsageTab(int32* indexOut = nullptr) const;
	// Re-read the rate-limit headers and push them, plus the live
	// session's own tally, at whichever usage surfaces are open.
	void _FeedUsage();

	// The project timer. Fires once a minute; wakes any role whose
	// frontmatter declares a `schedule:` and whose interval has elapsed.
	void _ScheduleTick();
	// Show or hide a tab's input pane according to its role.
	//
	// You type to the ordinary Claude conversation and to roles that
	// declare `input: true` (the tech lead). Everyone else receives work
	// by delegation, so their tab is a record to read rather than a prompt
	// to type into — a prompt box there invites the user to go round the
	// very chain the team exists to form.
	//
	// A tab the user has toggled by hand is left alone (see
	// ChatTabView::InputOverridden), so Cmd-I remains a working escape
	// hatch rather than something the next resync undoes.
	void _ApplyInputPolicy(ChatTabView* tab);
	// The scheduled-jobs half of the same tick (schedule.h): every job
	// whose interval has elapsed is started. Separate from the role
	// `schedule:` sweep above because the two mean different things — a
	// role check-in wakes a person, a job runs one named piece of work —
	// and only one clock is wanted for both.
	void _ScheduleJobsTick(time_t now);
	// Start one scheduled job: post it as a board card and run that card.
	// Reusing the board is what gives a job its assignee resolution, its
	// tab-opening, its claim, and the Doing/Done/Blocked record, without a
	// second copy of any of it. Returns whether it started.
	bool _RunScheduledJob(const schedule::Job& job);
	// MSG_SCHEDULE_RUN_NOW: run one job by its file path, out of turn,
	// without touching its interval.
	void _RunScheduledJobNow(const BMessage* msg);
	// The schedule in a window of its own.
	void _ShowScheduleInWindow();
	// True when there is a project to keep a schedule in; alerts and
	// returns false when there is not. Shared by the tab and the window so
	// both refuse for the same reason, in the same words.
	bool _HasProjectForSchedule();
	// View ▸ Scheduled Jobs: show the tab, or close it when it is already
	// in front — the same toggle the board and the reports use.
	void _ToggleSchedule();
	void _ShowScheduleTab();
	// The open schedule tab and its index, or null / -1. Never cached: a
	// tab can be closed, reordered or moved to another window.
	schedule_ui::ScheduleView* _ScheduleTab(int32* indexOut = nullptr) const;
	// Re-read .claude/schedules and push it at whichever surfaces are open.
	void _FeedSchedule();
	// The roster the board and the feed draw faces from: everyone in this
	// project with a claude:person name, their session file and their
	// role colour.
	std::vector<board_ui::Person> _TeamRoster() const;
	// Recount unread per person and push it at the tree and the tabs.
	void _RefreshUnreadCounts();

	void _RearmWatches();
	// Coalesce a burst of node-monitor messages into one refresh.
	void _ScheduleTreeRefresh();
	// Default model for new sessions in this project (ResolveModel tier 1).
	// Read from the claude:default_model attribute on fProjectDir whenever
	// the project directory changes; empty means "no project default".
	std::string    fProjectDefaultModel;
	BMenu*         fModelMenu     = nullptr;  // Model (top-level, active tab)
	SettingsDialog* fSettings      = nullptr;

	// ── Bottom input pane + find bar ───────────────────────────────────────────

	// ── Font zoom ──────────────────────────────────────────────────────────────

	// ── Project sidebar (docked left, Genio-style tree) ──────────────────────
	ProjectTreeView* fTree        = nullptr;  // team + sessions (Files later)
	board_ui::BoardWindow* fBoardWindow = nullptr;  // View ▸ Board; hidden, not closed
	activity_ui::ActivityWindow* fActivityWindow = nullptr;  // View ▸ Activity
	reports_ui::ReportsWindow* fReportsWindow = nullptr;  // View ▸ Reports
	docs_ui::DocsWindow* fDocsWindow = nullptr;  // Windows ▸ Docs; not team-gated
	usage_ui::UsageWindow* fUsageWindow = nullptr;  // Windows ▸ Usage; not team-gated
	// The docs/reports reading-pane zoom, persisted per window. Seeded
	// into a view when it is created and refreshed from the live tab at
	// save time; a factor changed in a closed view keeps its last saved
	// value rather than being tracked through every close.
	float fDocsZoom    = 1.0f;
	float fReportsZoom = 1.0f;
	float fUsageZoom   = 1.0f;
	schedule_ui::ScheduleWindow* fScheduleWindow = nullptr;  // View ▸ Scheduled Jobs
	// Board cards started by a scheduled job, card path → job path, so
	// _TaskFinished can record the run's outcome against the job it came
	// from. In memory only: a card carries no back-pointer, and a quit
	// mid-run leaves the job's last status empty, which the view reads as
	// "still running" — honest, and overwritten by the next run.
	std::map<std::string, std::string> fScheduledCards;
	// The project timer and what it has already done. Keyed by person,
	// holding when they were last woken.
	//
	// In memory rather than on disk, deliberately: the map is seeded with
	// "now" the first time a person is seen, so opening a window does not
	// immediately fire every overdue role at once. The cost is that a
	// restart restarts the clock, which is the right trade for a schedule
	// whose whole purpose is to run while the user is working.
	std::unique_ptr<BMessageRunner> fScheduleRunner;
	std::map<std::string, time_t>   fLastScheduled;
	// Unread board messages per person, recounted in _RefreshSessionList.
	// Held on the window because two surfaces draw it: the sidebar rows
	// and the tab strip.
	std::map<std::string, int> fUnreadByPerson;
	std::map<std::string, board_ui::TaskProgress> fRunningTasks;  // tasks with a turn in flight
	// Each running task's cancel flag, so Pause can reach a turn that
	// runs on a detached thread. Shared pointers: the thread holds one
	// end for the life of the turn, the window the other; erasing the
	// map entry can therefore never pull the flag out from under a turn
	// still consulting it.
	std::map<std::string, std::shared_ptr<std::atomic<bool>>> fTaskCancels;
	// Tasks being PAUSED: _TaskFinished routes these back to To do —
	// re-runnable, nobody notified — instead of recording a failure.
	std::set<std::string> fPausedTasks;
	// MSG_TASK_PAUSE: stop the named tasks' turns (or just park a Doing
	// card nobody is running) and return the cards to To do.
	void _PauseTasks(const BMessage* msg);
	BSplitView*    fSplit         = nullptr;  // [sidebar | tabs]; item 0 collapses
	float          fSplitterSize  = 0.0f;     // fSplit's native splitter width
	BMenuItem*     fSidebarItem   = nullptr;  // View > Project Sidebar (checkmark)
	BMenuItem*     fRestartItem   = nullptr;  // File > Restart (relabelled on a new build)
	ClaudeTabView* fTabView       = nullptr;  // hosts the session tab(s)

	// The front tab. Resolved through the tab view every time rather than
	// cached — same reasoning as _Session().
	ChatTabView* _Tab() const
		{ return fTabView != nullptr ? fTabView->FrontTab() : nullptr; }

	// Open a new tab. Per docs/TABS_PLAN.md §12.1 it inherits the current
	// tab's working directory, so a window stays on one project unless the
	// user deliberately re-points a tab.
	void _NewTab();

	// Reopen the tabs that were open when the app last quit. Deliberately
	// skipped when the window was launched with a prompt (Genio's "Ask
	// Claude about this"), where the user asked for one specific thing and
	// resurrecting old conversations would be noise.
	void _RestoreTabs(const BMessage& prefs);
	bool fAllowTabRestore = false;

	// Which record in the preferences file this window restores from and,
	// at load time only, identifies with. The app hands out one slot per
	// restored window at launch; a window opened afterwards takes slot 0
	// so it inherits sensible defaults rather than starting bare. Saving
	// does not use it — SaveAllWindowPrefs writes records in the order the
	// application holds its windows.
	int32 fPrefsSlot = 0;
	static bool sAppQuitting;

	// Last record produced for this window, so a save that cannot take
	// this window's lock in time still has something accurate to write
	// rather than dropping the window from the layout entirely.
	mutable std::mutex fRecordMutex;
	BMessage           fCachedRecord;
	bool               fHasCachedRecord = false;

	// Window minimum size (computed in _BuildLayout from the fixed row
	// heights); used to clamp a restored frame so it never starts below
	// the floor that keeps the input bar visible.
	float          fWindowMinW    = 360.0f;
	float          fWindowMinH    = 300.0f;

	// ── Conversation state ───────────────────────────────────────────────────
	// The conversation itself — settings, history, tokens, worker thread —
	// lives in ChatSession (see chat_session.h), and is OWNED by the tab
	// view, so a tab carries its whole conversation. The window reaches it
	// through _Session(), which always resolves to the front tab: caching
	// a raw pointer here would go stale on the next tab switch.
	//
	// NULLABLE: null whenever the front tab is not a conversation (the
	// board tab). Every caller outside construction must check.
	ChatSession* _Session() const
		{ ChatTabView* tab = _Tab();
		  return tab != nullptr ? tab->Session() : nullptr; }

	// ── Code-block streaming state ───────────────────────────────────────────

	// ── WebFetch HTML stripping ──────────────────────────────────────────────
	// True once a thinking chunk has arrived this turn, so the first real
	// text chunk can insert a separator after the dim reasoning block.

	// ── Styling ─────────────────────────────────────────────────────────────
	styling::Theme       fTheme;
	styling::LanguageSet fLangSet;
	styling::CodeStyler* fStyler      = nullptr;

	// Code views kept for cleanup.

	// ── Export transcript ─────────────────────────────────────────────────────
	BFilePanel*    fExportPanel   = nullptr;  // lazily created B_SAVE_PANEL

	// ── Working-directory picker ─────────────────────────────────────────────
	// Cached like fExportPanel. BFilePanel does NOT delete itself when
	// dismissed (hideWhenDone defaults to true — it only hides), and each
	// instance owns a BWindow costing 3 semaphores, so creating one per
	// Browse click leaked them until the app quit.
	// ── Mode (Simple / Team) ────────────────────────────────────────────
	// What this window IS. Simple is one conversation with Claude and
	// nothing else; Team adds the sidebar, the people and the project
	// views. Per window, because a window is one project and a scratch
	// chat should be able to sit beside a team project.
	//
	// Nothing is deleted by switching to Simple: the team file, the board
	// and the schedules stay on disk, they are simply not shown and not
	// run. Switching back restores them.
	bool fTeamMode = true;
	// Whether the user has made an explicit Simple/Team choice for this
	// window, as opposed to the mode being derived from the project.
	//
	// The distinction is what lets the mode follow the project without
	// overriding a deliberate decision: a team file appearing (a clone, a
	// git pull, a team just created) switches a derived window to Team,
	// but leaves alone a window the user has deliberately put in Simple.
	// Saved as "team_mode_chosen", because "team_mode" is always written
	// and so cannot say whether anyone asked for it.
	bool fTeamModeChosen = false;
	// The saved mode itself, stashed by _LoadGuiPrefs and APPLIED by the
	// constructor — the one place where every source of the project
	// directory (the prefs record, or the launch path adopted after the
	// prefs return) has had its say. Deriving the mode inside the prefs
	// load read an empty fProjectDir for one spawn path or the other,
	// whichever order the two restores ran in.
	bool fSavedTeamMode = true;
	// Set once the window's chrome exists and its preferences have been
	// applied. _SyncModeToProject does nothing before that: it is called
	// from _RefreshSessionList, which also runs during construction, and
	// changing the mode then would rewrite a half-built window's record.
	bool fModeSyncArmed = false;
	// The menu entries that exist only in Team mode. The MENU is recorded
	// alongside the item because these are spread over more than one menu
	// (View for the tab forms, Windows for the windowed ones) — matching
	// an item against the wrong menu would re-parent it on the way back.
	// The index is the one it was built at, so the original order is
	// restored.
	struct TeamMenuEntry {
		BMenuItem* item  = nullptr;
		BMenu*     menu  = nullptr;
		int32      index = 0;
	};
	std::vector<TeamMenuEntry> fTeamViewItems;

	// Apply the mode to this window: the sidebar, the View menu, the
	// project tree's Views section, any open view tabs, and the project
	// timer. Also pushed onto every session so the team TOOLS follow —
	// offering Ask in a window with no team UI would post board cards the
	// user cannot see.
	void _SetTeamMode(bool team);
	// The mode a window should start in when its prefs do not say: Team
	// when the project lists anybody in .claude/team, else Simple. A saved
	// choice always wins over this.
	bool _DefaultTeamMode() const;
	// Whether this project has a team at all — the authority for what
	// mode is even available.
	bool _ProjectHasTeam() const;
	// Bring the mode back in line with the project. Called whenever the
	// project or its team file may have changed; see fTeamModeChosen for
	// what it will and will not override.
	void _SyncModeToProject();
	// Create a team for this project from the generic template, used when
	// the user switches a team-less project into Team mode. Refuses (and
	// says why) if the project already has a team or the template cannot
	// be found. Returns whether a team now exists.
	bool _CreateTeamFromTemplate();

	BFilePanel*    fBrowsePanel   = nullptr;  // lazily created B_OPEN_PANEL

	// ── Scroll tracking (sticky-scroll) ─────────────────────────────────────
	// No flag is kept: every append site samples _IsNearBottom() before
	// inserting and follows the output only if the user was already at the
	// bottom. The previous fUserScrolled member was never set to true, so
	// every "don't scroll" check passed and appends always jumped to the
	// end — which is what defeated scrolling back to read.

	// ── Spinner timer ────────────────────────────────────────────────────────

	// ── Inline thinking spinner state ─────────────────────────────────────────
	// The spinner frame is drawn in fSpinnerView, a fixed-height strip
	// directly below the chat. It is deliberately NOT written into fOutput:
	// rewriting trailing text every 80 ms reflowed the document and fought
	// the scroll position, which made the view jitter during a reply.
	// fSpinnerActive guards the tick. A fresh verb + clock per turn.

	// ── Turn timing & tool tracking ───────────────────────────────────────────

	// ── Worker thread ────────────────────────────────────────────────────────
	// Owned by fSession now; the window only observes it (IsBusy) and
	// joins it via fSession->Join() when MSG_WORKER_DONE arrives.

	// ── Remote control (Telegram bridge) ──────────────────────────────────────
	// The history mutex now lives in ChatSession (fSession->MessagesMutex()),
	// which guards snapshots taken by the poller thread against the window
	// thread that swaps/appends. NOTE: ~ChatWindow explicitly cancels and
	// joins the worker in its body, because fRemote is declared after
	// fSession and would otherwise be destroyed while a running worker
	// still holds a borrowed pointer to it.
	// Background poller that lets allowed Telegram users drive turns on this
	// machine. Null until Tools > Remote Control is enabled. _ToggleRemote()
	// owns the lifecycle; the destructor stops it cleanly.
	std::unique_ptr<telegram::RemoteControl> fRemote;
	void _ToggleRemote();  // Tools > Remote Control: start/stop the poller

};

#endif // HAIKU_CLAUDE_CLI_CHAT_WINDOW_H
