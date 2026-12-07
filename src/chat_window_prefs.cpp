// chat_window_prefs.cpp — ChatWindow's persisted GUI-preferences load/save
// (window frame, chat zoom, last-used model), split out of chat_window.cpp
// for navigability. The prefs live in a flattened BMessage at
// paths::GuiPrefsPath(). These implement ChatWindow:: members declared in
// chat_window.h and share the class's private state like any other method.

#include "chat_window.h"

#include <mutex>
#include <string>
#include <vector>

#include <Application.h>
#include <Entry.h>
#include <File.h>
#include <Message.h>
#include <Screen.h>
#include <SplitView.h>

#include "config.h"
#include "gui_prefs.h"
#include "paths.h"

// Global GUI preferences — a flattened BMessage at paths::GuiPrefsPath().
// ---------------------------------------------------------------------------

// Apply this window's slice of the preferences file.
//
// The slot is assigned by whoever created the window: the app hands out
// one per restored window at launch, and a window opened later takes slot
// 0 so it inherits sensible defaults (zoom, model, sidebar) rather than
// starting bare. A slot with no record leaves every default in place.
void ChatWindow::_LoadGuiPrefs()
{
	const BMessage file = guiprefs::LoadFile();
	BMessage prefs;
	if (!guiprefs::WindowAt(file, fPrefsSlot, prefs)) return;

	// Window frame — clamp into the current screen so a prefs file from
	// a larger display doesn't park the window off-screen. This matters
	// whenever the settings directory is shared between machines: a frame
	// saved on a 5120x2160 desktop leaves the window invisible on a 1080p
	// screen, with the app still running and listed in the Deskbar.
	BRect frame;
	if (prefs.FindRect("frame", &frame) == B_OK && frame.IsValid()
			&& frame.Width() > 200 && frame.Height() > 150) {
		// Clamp to the window minimum so a small saved frame can't start
		// the window below the floor that keeps the input bar visible.
		float rw = frame.Width();
		float rh = frame.Height();
		if (rw < fWindowMinW) rw = fWindowMinW;
		if (rh < fWindowMinH) rh = fWindowMinH;

		BPoint origin = frame.LeftTop();

		BScreen screen(this);
		const BRect bounds = screen.Frame();
		if (bounds.IsValid()) {
			// Leave the title tab reachable: a window placed flush with
			// the screen top can't be dragged back into view.
			const float kTabAllowance = 24.0f;
			const float usableTop = bounds.top + kTabAllowance;

			// Never ask for more room than the screen actually has. The
			// usable height excludes the tab allowance, otherwise pushing
			// the origin down below would run the window off the bottom.
			if (rw > bounds.Width())          rw = bounds.Width();
			if (rh > bounds.bottom - usableTop) rh = bounds.bottom - usableTop;

			if (origin.x + rw > bounds.right)  origin.x = bounds.right - rw;
			if (origin.y + rh > bounds.bottom) origin.y = bounds.bottom - rh;
			if (origin.x < bounds.left) origin.x = bounds.left;
			if (origin.y < usableTop)   origin.y = usableTop;
		}

		MoveTo(origin);
		ResizeTo(rw, rh);
	}

	float zoom = 1.0f;
	if (prefs.FindFloat("zoom", &zoom) == B_OK
			&& zoom >= 0.6f && zoom <= 2.5f) {
		// Empty buffer at this point, so this just records the factor and
		// makes new text arrive pre-scaled. Guarded like every other
		// _Tab() use: the front tab is only a conversation when a
		// conversation is in front, and the board is a tab too.
		if (_Tab() != nullptr)
			_Tab()->SetZoomFactor(zoom);
	}

	// Restore the splitter weight of the sidebar relative to the chat.
	// Its VISIBILITY is deliberately not restored from the file: the
	// sidebar follows the MODE at start (user decision 2026-10-08). In
	// Team mode it is the way into the team, so a team window always
	// opens with it visible; Simple mode has nothing to put in it, and
	// _SetTeamMode below collapses it. Restoring the saved flag here
	// used to fight the mode block that runs after — a window could
	// open with the sidebar collapsed while View ▸ Project Sidebar sat
	// checked — and a stale "hidden" from last week is not a decision
	// about today anyway. Cmd-B still hides it for the session.
	if (fSplit) {
		float sidebarWeight = 0.0f;
		if (prefs.FindFloat("sidebar_weight", &sidebarWeight) == B_OK
				&& sidebarWeight > 0.0f && sidebarWeight < 5.0f)
			fSplit->SetItemWeight((int32)0, sidebarWeight, false);
		fSplit->SetItemWeight((int32)1, 1.0f, true);
	}

	// The mode is derived AFTER the project directory is restored below —
	// deriving it here, as this block originally did, read an EMPTY
	// fProjectDir on every restored window ("no project, no team"), put
	// the window through a bogus Simple pass, and the sidebar never
	// recovered even once the real project arrived.

	// Restore the splitter weight of the chat relative to the input pane.
	if (_Tab() != nullptr) {
		float inputWeight = 0.0f;
		if (prefs.FindFloat("input_weight", &inputWeight) == B_OK
				&& inputWeight > 0.0f && inputWeight < 5.0f)
			_Tab()->SetInputPaneWeight(inputWeight);
	}

	// Reopen previously-open tabs before anything else reads the front tab,
	// so the model/zoom restore below applies to the tab that ends up in
	// front rather than to a tab that is about to be replaced.
	_RestoreTabs(prefs);

	// "Always show tab bar" — app-wide, like WebPositive's equivalent.
	bool alwaysTabs = false;
	if (prefs.FindBool("always_show_tabs", &alwaysTabs) == B_OK
			&& fTabView != nullptr) {
		fTabView->SetAlwaysShowTabBar(alwaysTabs);
		if (fTabBarItem) fTabBarItem->SetMarked(alwaysTabs);
	}

	// App-wide project directory: the base every session inherits unless it
	// has its own working directory (config::ResolveWorkingDir).
	const char* projectDir = nullptr;
	if (prefs.FindString("project_dir", &projectDir) == B_OK
			&& projectDir != nullptr && projectDir[0])
		_SetProjectDir(projectDir);

	// Reading-pane zoom for the docs and reports views, clamped like
	// the chat's. Applied when a view is created (_ShowDocsTab etc.).
	{
		float z = 0.0f;
		if (prefs.FindFloat("docs_zoom", &z) == B_OK
				&& z >= 0.6f && z <= 2.5f)
			fDocsZoom = z;
		if (prefs.FindFloat("reports_zoom", &z) == B_OK
				&& z >= 0.6f && z <= 2.5f)
			fReportsZoom = z;
		if (prefs.FindFloat("usage_zoom", &z) == B_OK
				&& z >= 0.6f && z <= 2.5f)
			fUsageZoom = z;
	}

	// The saved mode is only STASHED here, never applied: a window opened
	// with -w (or from Genio) has no project directory yet — the
	// constructor adopts the launch path only after this function
	// returns, precisely so a restored project_dir can win. The
	// constructor derives and applies the mode once the directory is
	// final; see fSavedTeamMode in the header.
	{
		fTeamModeChosen = false;
		prefs.FindBool("team_mode_chosen", &fTeamModeChosen);
		fSavedTeamMode = true;
		prefs.FindBool("team_mode", &fSavedTeamMode);
	}

	// Last-used model. The decision of which tier wins — project default,
	// a model pinned in config.json / on the command line, or the
	// auto-saved last-used one — belongs to config::ResolveModel and is
	// not repeated here. A loaded session still overrides this later.
	const char* model = nullptr;
	std::string lastUsed;
	if (prefs.FindString("model", &model) == B_OK && model && model[0])
		lastUsed = model;

	// Guarded: _Session() answers null whenever the front tab is not a
	// conversation (the crash-skill's standing trap). _RestoreTabs runs
	// just above and can leave a VIEW tab in front — restored layouts
	// have done so — and the model restore is meaningless without a
	// session anyway: a loaded session overrides it later regardless.
	if (ChatSession* const session = _Session()) {
		const std::string resolved = config::ResolveModel(
			std::string(), fProjectDefaultModel, session->ConfigModel(),
			lastUsed);
		if (!resolved.empty() && resolved != session->Model()) {
			session->SetModel(resolved);
			_UpdateTitle();
			if (_Tab() != nullptr) _Tab()->UpdateTokenBarPrice();
			if (fModelMenu) {
				// Menu is on this window's own menu bar — no lock needed.
				for (int32 i = 0; i < fModelMenu->CountItems(); ++i) {
					BMenuItem* it = fModelMenu->ItemAt(i);
					if (it) it->SetMarked(it->Label()
						&& session->Model() == it->Label());
				}
			}
		}
	}
}

// This window's own record: everything that used to be written at the top
// level of the preferences file.
BMessage ChatWindow::_BuildPrefsRecord()
{
	BMessage prefs;
	// While fullscreen, Frame() is the screen. Saving that would reopen the
	// window screen-filling but bordered and with its menu bar back — a
	// state the user never chose. The frame fullscreen will restore to is
	// the one that means anything next launch.
	prefs.AddRect("frame", fFullScreen ? fRestoreFrame : Frame());
	prefs.AddString("project_dir", fProjectDir.c_str());
	// The window's mode. Per window for the same reason sidebar_shown is:
	// a window is one project.
	prefs.AddBool("team_mode", fTeamMode);
	// Whether anyone asked for that mode. Without this the file cannot
	// say the difference between a deliberate Simple in a team project
	// and a mode merely derived from a project that had no team at the
	// time — and the two must be treated differently when the team file
	// later appears. See _SyncModeToProject.
	prefs.AddBool("team_mode_chosen", fTeamModeChosen);
	prefs.AddBool("always_show_tabs",
	              fTabView != nullptr && fTabView->AlwaysShowTabBar());

	// Zoom, model and input-pane weight live on the front tab. There is
	// one when this runs from Cmd-Q, from the View/Project menu actions,
	// and — since closing the last tab quits the window with the tab still
	// in place (ClaudeTabView::_CloseTab) — from Cmd-W at one tab too. The
	// only way to get here without a front tab is OnTabRemoved's backstop
	// quit after some other removal emptied the view. Rather than reset
	// the user's layout to defaults on that path, carry the values forward
	// from the last save: stale is better than lost, and the file is
	// rewritten wholesale below so they would otherwise vanish.
	ChatTabView* const front = _Tab();
	if (front != nullptr) {
		prefs.AddFloat("zoom", front->ZoomFactor());
		if (front->Session() != nullptr)
			prefs.AddString("model", front->Session()->Model().c_str());
		prefs.AddFloat("input_weight", front->InputPaneWeight());
	} else {
		const BMessage oldFile = guiprefs::LoadFile();
		BMessage previous;
		if (guiprefs::WindowAt(oldFile, fPrefsSlot, previous)) {
			float f = 0.0f;
			const char* s = nullptr;
			if (previous.FindFloat("zoom", &f) == B_OK)
				prefs.AddFloat("zoom", f);
			if (previous.FindString("model", &s) == B_OK && s && s[0])
				prefs.AddString("model", s);
			if (previous.FindFloat("input_weight", &f) == B_OK)
				prefs.AddFloat("input_weight", f);
		}
	}

	// The open tabs, as session-file paths. A tab whose conversation was
	// never saved has no path and is skipped: it has nothing to restore.
	// Sessions auto-save after every completed turn, so anything with
	// content is covered.
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab == nullptr || tab->Session() == nullptr) continue;
			const std::string& path = tab->Session()->SessionPath();
			if (!path.empty())
				prefs.AddString("open_tab", path.c_str());
		}

		// Restart fidelity (docs/DEV_RELOAD_PLAN.md §3): per tab, in tab
		// order, where its transcript was scrolled and what was typed but
		// not sent. Separate from open_tab, which older builds read and
		// which is left exactly as it was. Matched back by path, so a
		// session deleted in between cannot shift one tab's state onto
		// another. A tab that was never saved has no path, but a draft
		// typed into it is the loss that hurts most — so it is recorded
		// too, and comes back as a blank tab holding the draft.
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab == nullptr || tab->Session() == nullptr) continue;
			const std::string path = tab->Session()->SessionPath();
			const std::string draft = tab->InputText();
			if (path.empty() && draft.empty()) continue;
			BMessage state;
			state.AddString("path", path.c_str());
			state.AddBool("at_bottom", tab->IsScrolledToBottom());
			state.AddInt32("top_offset", tab->TopVisibleOffset());
			if (!draft.empty()) state.AddString("draft", draft.c_str());
			prefs.AddMessage("tab_state", &state);
		}
		// Which one was in front, by path for the same reason.
		if (front != nullptr && front->Session() != nullptr
		    && !front->Session()->SessionPath().empty())
			prefs.AddString("front_tab",
			                front->Session()->SessionPath().c_str());
	}
	// Docs/reports zoom: refreshed from the live tab when one is open,
	// else the last known value rides along.
	if (docs_ui::DocsView* docs = _DocsTab())
		fDocsZoom = docs->ZoomFactor();
	if (reports_ui::ReportsView* reports = _ReportsTab())
		fReportsZoom = reports->ZoomFactor();
	if (usage_ui::UsageView* usage = _UsageTab())
		fUsageZoom = usage->ZoomFactor();
	prefs.AddFloat("docs_zoom",    fDocsZoom);
	prefs.AddFloat("reports_zoom", fReportsZoom);
	prefs.AddFloat("usage_zoom",   fUsageZoom);

	// Splitter weight (relative width of the sidebar). Visibility is not
	// recorded: at start the sidebar follows the mode (_LoadGuiPrefs), so
	// a saved flag would only suggest a say it does not have.
	if (fSplit) {
		prefs.AddFloat("sidebar_weight",  fSplit->ItemWeight((int32)0));
	}

	return prefs;
}


// Rewrite the preferences file from every live window.
//
// The file describes the whole layout, so it cannot be written by one
// window in isolation: with several open, whichever saved last would
// erase the others. Each save therefore walks the application's windows
// and writes them all, in the order the app holds them.
//
// `excluding` is the window that is going away, and is omitted — closing
// one window of several should drop it from the layout. On application
// quit that is the wrong behaviour (every window is closing, and all of
// them should come back), which is what sAppQuitting suppresses: the app
// writes the full layout once before teardown starts, and the individual
// windows then leave the file alone.
void ChatWindow::SaveAllWindowPrefs(ChatWindow* excluding)
{
	if (sAppQuitting || be_app == nullptr) return;

	BMessage file('GPRF');
	// The file is rewritten from scratch, so anything app-level — the
	// recent-projects list — has to be carried across or each save would
	// quietly erase it.
	guiprefs::CarryForwardAppKeys(guiprefs::LoadFile(), file);

	bool hasRecords = false;
	const bool appLocked = be_app->Lock();
	for (int32 i = 0; i < be_app->CountWindows(); ++i) {
		ChatWindow* win = dynamic_cast<ChatWindow*>(be_app->WindowAt(i));
		if (win == nullptr || win == excluding) continue;

		// Reading another window's state needs that window's lock, since
		// every BWindow runs its own thread — but taking one window's lock
		// from another window's thread is how BeAPI deadlocks are made.
		// Time out rather than block: a window busy enough to hold its own
		// lock for 50ms is rare, and the cost of losing that race is one
		// slightly stale record, not a hung quit.
		//
		// The window doing the saving is already locked by virtue of
		// running in its own handler, so it is read directly.
		const bool mine = win->IsLocked();
		if (mine || win->LockWithTimeout(50000) == B_OK) {
			BMessage record = win->_BuildPrefsRecord();
			win->_CacheRecord(record);
			guiprefs::AddWindow(file, record);
			hasRecords = true;
			if (!mine) win->Unlock();
		} else {
			// Fall back to what that window last wrote. Dropping it would
			// silently delete a window from the restored layout, which is
			// far worse than restoring it at a slightly old size.
			BMessage cached;
			if (win->_CachedRecord(cached)) {
				guiprefs::AddWindow(file, cached);
				hasRecords = true;
			}
		}
	}
	if (appLocked) be_app->Unlock();

	// Writing a file with no window records would discard the layout, so
	// leave the previous one in place. (Checked before the carry-forward
	// keys could make the message look non-empty.)
	if (hasRecords) guiprefs::WriteFile(file);
}


// The last record this window produced, kept so SaveAllWindowPrefs can
// still describe a window whose lock it could not take in time. Guarded by
// its own mutex because it is written from the owning window's thread and
// read from whichever window is doing the saving.
void ChatWindow::_CacheRecord(const BMessage& record)
{
	std::lock_guard<std::mutex> lock(fRecordMutex);
	fCachedRecord = record;
	fHasCachedRecord = true;
}


bool ChatWindow::_CachedRecord(BMessage& out) const
{
	std::lock_guard<std::mutex> lock(fRecordMutex);
	if (!fHasCachedRecord) return false;
	out = fCachedRecord;
	return true;
}


void ChatWindow::_SaveGuiPrefs()
{
	SaveAllWindowPrefs(nullptr);
}


// Reopen the tabs recorded by _SaveGuiPrefs, with their scroll positions
// and unsent drafts, and bring the tab that was in front back to the front.
// The first entry is loaded into the window's existing tab; each subsequent
// one gets a tab of its own.
//
// Missing or corrupt session files are simply skipped — session::Load
// returns an empty object and ChatTabView::LoadSession bails — so a deleted
// session cannot stop the window from opening.
void ChatWindow::_RestoreTabs(const BMessage& prefs)
{
	if (!fAllowTabRestore || fTabView == nullptr) return;

	// Collect the paths that actually still exist BEFORE creating anything.
	//
	// The previous version created a tab and then loaded into it, so a
	// session deleted since the last quit produced a tab with nothing in
	// it — the blank tab. Its own comment claimed such files were
	// "skipped"; only the load was skipped, not the tab. Filtering first
	// also removes the second hazard: an empty entry used to be skipped by
	// `continue` while the loop index had already moved past 0, so the
	// window kept its original untouched tab AND created another.
	//
	// Each entry is a conversation to reopen and/or a draft to put back.
	// tab_state (newer builds) carries both, plus the scroll position;
	// without it, fall back to the plain open_tab list.
	struct Entry {
		std::string path;        // "" = no conversation, just a draft
		std::string draft;
		bool        atBottom  = true;
		int32       topOffset = -1;
	};
	std::vector<Entry> entries;
	BMessage state;
	for (int32 i = 0; prefs.FindMessage("tab_state", i, &state) == B_OK; ++i) {
		Entry e;
		const char* s = nullptr;
		if (state.FindString("path", &s) == B_OK && s) e.path = s;
		if (state.FindString("draft", &s) == B_OK && s) e.draft = s;
		state.FindBool("at_bottom", &e.atBottom);
		state.FindInt32("top_offset", &e.topOffset);
		// A conversation deleted since the last quit is not reopened —
		// but a draft that was typed into it still comes back, in a
		// blank tab, rather than being lost with it.
		if (!e.path.empty() && !BEntry(e.path.c_str()).Exists())
			e.path.clear();
		if (e.path.empty() && e.draft.empty()) continue;
		entries.push_back(std::move(e));
	}
	if (entries.empty()) {
		const char* path = nullptr;
		for (int32 i = 0; prefs.FindString("open_tab", i, &path) == B_OK; ++i) {
			if (path == nullptr || path[0] == '\0') continue;
			if (!BEntry(path).Exists()) continue;
			Entry e;
			e.path = path;
			entries.push_back(std::move(e));
		}
	}
	if (entries.empty()) return;

	bool first = true;
	for (const Entry& e : entries) {
		// The window already has one tab; the first entry goes into it.
		if (!first) _NewTab();
		first = false;
		ChatTabView* const tab = _Tab();
		if (tab == nullptr) continue;
		if (!e.path.empty()) {
			// A file that exists but will not parse would otherwise leave
			// the tab we just made sitting empty. Close it again rather
			// than present a blank tab the user has to work out the
			// meaning of — unless there is a draft to give back in it.
			if (!tab->LoadSession(e.path)) {
				if (e.draft.empty() && fTabView->CountTabs() > 1) {
					fTabView->CloseFrontTab();
					continue;
				}
			} else {
				tab->RestoreScroll(e.topOffset, e.atBottom);
			}
		}
		if (!e.draft.empty()) tab->SetInputText(e.draft);
	}

	// Bring back the tab that was in front; the first one if it is gone.
	const char* frontPath = nullptr;
	int32 frontIndex = 0;
	if (prefs.FindString("front_tab", &frontPath) == B_OK && frontPath) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* const tab = fTabView->TabAt(i);
			if (tab != nullptr && tab->Session() != nullptr
			    && tab->Session()->SessionPath() == frontPath) {
				frontIndex = i;
				break;
			}
		}
	}
	fTabView->SelectTabAt(frontIndex);
}
