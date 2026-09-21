// chat_window_prefs.cpp — ChatWindow's persisted GUI-preferences load/save
// (window frame, chat zoom, last-used model), split out of chat_window.cpp
// for navigability. The prefs live in a flattened BMessage at
// paths::GuiPrefsPath(). These implement ChatWindow:: members declared in
// chat_window.h and share the class's private state like any other method.

#include "chat_window.h"

#include <string>
#include <vector>

#include <Entry.h>
#include <File.h>
#include <Message.h>
#include <Screen.h>
#include <SplitView.h>

#include "config.h"
#include "paths.h"

// Global GUI preferences — a flattened BMessage at paths::GuiPrefsPath().
// ---------------------------------------------------------------------------

void ChatWindow::_LoadGuiPrefs()
{
	BFile file(paths::GuiPrefsPath().c_str(), B_READ_ONLY);
	if (file.InitCheck() != B_OK) return;
	BMessage prefs;
	if (prefs.Unflatten(&file) != B_OK) return;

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
		// makes new text arrive pre-scaled.
		_Tab()->SetZoomFactor(zoom);
	}

	// Restore the splitter weight of the sidebar relative to the chat, and
	// whether it was collapsed. Default is shown: the tree is the primary
	// way into the project's conversations.
	if (fSplit) {
		float sidebarWeight = 0.0f;
		if (prefs.FindFloat("sidebar_weight", &sidebarWeight) == B_OK
				&& sidebarWeight > 0.0f && sidebarWeight < 5.0f)
			fSplit->SetItemWeight((int32)0, sidebarWeight, false);
		fSplit->SetItemWeight((int32)1, 1.0f, true);

		bool shown = true;
		prefs.FindBool("sidebar_shown", &shown);
		fSplit->SetItemCollapsed(0, !shown);
		fSplit->SetSplitterSize(shown ? fSplitterSize : 0.0f);
		if (fSidebarItem != nullptr) fSidebarItem->SetMarked(shown);
	}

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

	// Last-used model. The decision of which tier wins — project default,
	// a model pinned in config.json / on the command line, or the
	// auto-saved last-used one — belongs to config::ResolveModel and is
	// not repeated here. A loaded session still overrides this later.
	const char* model = nullptr;
	std::string lastUsed;
	if (prefs.FindString("model", &model) == B_OK && model && model[0])
		lastUsed = model;

	const std::string resolved = config::ResolveModel(
		std::string(), fProjectDefaultModel, _Session()->ConfigModel(), lastUsed);
	if (!resolved.empty() && resolved != _Session()->Model()) {
		_Session()->SetModel(resolved);
		_UpdateTitle();
		if (_Tab() != nullptr) _Tab()->UpdateTokenBarPrice();
		if (fModelMenu) {
			// Menu is on this window's own menu bar — no lock needed.
			for (int32 i = 0; i < fModelMenu->CountItems(); ++i) {
				BMenuItem* it = fModelMenu->ItemAt(i);
				if (it) it->SetMarked(it->Label() && _Session()->Model() == it->Label());
			}
		}
	}
}

void ChatWindow::_SaveGuiPrefs()
{
	paths::MkdirP(paths::ConfigDir());
	BMessage prefs('GPRF');
	prefs.AddRect("frame", Frame());
	prefs.AddString("project_dir", fProjectDir.c_str());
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
		BFile old(paths::GuiPrefsPath().c_str(), B_READ_ONLY);
		BMessage previous;
		if (old.InitCheck() == B_OK && previous.Unflatten(&old) == B_OK) {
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
	}
	// Splitter weight (relative width of the sidebar) and its visibility.
	if (fSplit) {
		prefs.AddFloat("sidebar_weight",  fSplit->ItemWeight((int32)0));
		prefs.AddBool ("sidebar_shown",  !fSplit->IsItemCollapsed(0));
	}

	BFile file(paths::GuiPrefsPath().c_str(),
	           B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() == B_OK)
		prefs.Flatten(&file);
}


// Reopen the tabs recorded by _SaveGuiPrefs. The first path is loaded into
// the window's existing tab; each subsequent one gets a tab of its own.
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
	std::vector<std::string> paths;
	const char* path = nullptr;
	for (int32 i = 0; prefs.FindString("open_tab", i, &path) == B_OK; ++i) {
		if (path == nullptr || path[0] == '\0') continue;
		BEntry entry(path);
		if (!entry.Exists()) continue;
		paths.emplace_back(path);
	}
	if (paths.empty()) return;

	for (size_t i = 0; i < paths.size(); ++i) {
		// The window already has one tab; the first session goes into it.
		if (i > 0) _NewTab();
		ChatTabView* const tab = _Tab();
		if (tab == nullptr) continue;
		// A file that exists but will not parse would otherwise leave the
		// tab we just made sitting empty. Close it again rather than
		// present a blank tab the user has to work out the meaning of.
		if (!tab->LoadSession(paths[i]) && i > 0)
			fTabView->CloseFrontTab();
	}

	// Leave the first tab in front rather than the last one restored.
	fTabView->SelectTabAt(0);
}
