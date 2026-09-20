// chat_window_sessions.cpp — ChatWindow's project-sidebar methods
// (toggle / refresh / open / delete / rename), split out of chat_window.cpp
// for navigability. These implement ChatWindow:: members declared in
// chat_window.h and share the class's private state like any other method.
//
// The sidebar is a ProjectTreeView docked in fSplit (item 0). It is an
// ordinary child of this window, so — unlike the floating SessionWindow it
// replaced — none of this needs to lock another looper.

#include "chat_window.h"

#include <set>
#include <string>
#include <vector>

#include <Alert.h>
#include <SplitView.h>

#include "agents.h"
#include "config.h"
#include "gui_widgets.h"     // RenameModal
#include "paths.h"
#include "project_tree.h"
#include "session_store.h"

// ---------------------------------------------------------------------------
// Sidebar visibility
// ---------------------------------------------------------------------------

// View ▸ Project Sidebar (Cmd-B). Collapses split item 0 rather than hiding
// the view, so the layout stays consistent; the splitter is zeroed while
// collapsed so nothing is left behind on the left edge.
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

// Rebuild the tree from the BFS session store. This is a per-project
// browser (a window is one project): a session is shown if it belongs to
// this project, or if it predates projects and so belongs to none yet —
// hiding those would strand every conversation from before the attribute
// existed. Opening one here and letting it auto-save files it under this
// project, so the legacy set migrates itself as it is used. A window with
// no project set has nothing to filter by and shows everything.
void ChatWindow::_RefreshSessionList()
{
	if (fTree == nullptr) return;

	std::vector<session::SessionInfo> shown;
	for (const session::SessionInfo& s : session::List()) {
		if (!fProjectDir.empty() && !s.project.empty()
		    && s.project != fProjectDir)
			continue;
		shown.push_back(s);
	}

	// The team is the agent registry for THIS project: the user library
	// plus <root>/.claude/agents. NOTE: agents::Load replaces a process-
	// wide registry, so two project windows with different .claude/agents
	// will each see whichever loaded last (docs/TABS_PLAN.md phase 2.5b
	// tracks the per-session registry that fixes this). Loading on every
	// refresh at least means the front window is usually right.
	agents::Load(paths::UserAgentsDir(), paths::ProjectAgentsDir(fProjectDir));
	std::vector<RoleInfo> roles;
	for (const agents::Agent& a : agents::All())
		roles.push_back({ a.name, a.color });

	fTree->SetProjectName(paths::Leaf(fProjectDir));
	fTree->SetTeam(roles, shown);
	_SyncTreeOpenState();
}

// Re-mark which conversations are open in a tab and which is in front.
// Called on every tab switch; it touches no files.
void ChatWindow::_SyncTreeOpenState()
{
	if (fTree == nullptr) return;
	std::set<std::string> open;
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab && tab->Session() && !tab->Session()->SessionPath().empty())
				open.insert(tab->Session()->SessionPath());
		}
	}
	const std::string front = (_Session() != nullptr)
		? _Session()->SessionPath() : std::string();
	fTree->SetOpenSessions(open, front);
}

// ---------------------------------------------------------------------------
// New conversation in a role
// ---------------------------------------------------------------------------

// Double-click on a role in the tree (or its context menu). Opens a new tab
// the usual way — inheriting the front tab's settings — then binds it to
// the role. The role's own model, if its definition names one, replaces
// the inherited model: starting a conversation AS the architect is a more
// specific statement than "same as the tab I was looking at".
void ChatWindow::_NewSessionInRole(const std::string& role)
{
	_NewTab();
	ChatSession* session = _Session();
	if (session == nullptr) return;
	session->SetRole(role);

	if (const agents::Agent* agent = agents::Find(role)) {
		if (!agent->model.empty()) {
			session->SetModel(config::ResolveModel(agent->model,
				fProjectDefaultModel, session->ConfigModel(), std::string()));
			if (_Tab() != nullptr) _Tab()->UpdateTokenBarPrice();
		}
	}
	_SyncChromeToSession();
}

// The team's role names, for the Settings picker. Reads the registry as
// last loaded by _RefreshSessionList (this window's project).
std::vector<std::string> ChatWindow::_RoleNames() const
{
	std::vector<std::string> names;
	for (const agents::Agent& a : agents::All())
		names.push_back(a.name);
	return names;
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

	// Open lands in a tab; it never overwrites the conversation in front.
	// In order: a tab already showing this session just comes forward; a
	// pristine front tab (nothing typed, nothing saved) is reused rather
	// than left as an orphan; otherwise a new tab is opened for it.
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab && tab->Session() && tab->Session()->SessionPath() == path) {
				fTabView->SelectTabAt(i);
				return;
			}
		}
	}
	ChatTabView* front = _Tab();
	const bool frontIsPristine = front != nullptr && front->Session() != nullptr
		&& front->Session()->SessionPath().empty()
		&& front->Session()->Messages().empty();
	if (!frontIsPristine) {
		_NewTab();
		front = _Tab();
	}
	// LoadSession replays the conversation into the tab's transcript and
	// sets the session path; the tab posts MSG_TAB_STATE so this window
	// resyncs its title, settings dialog and model checkmark.
	if (front != nullptr) front->LoadSession(path);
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
