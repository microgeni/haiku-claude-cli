// chat_window_sessions.cpp — ChatWindow's session-sidebar methods
// (toggle / refresh / load / delete / rename), split out of chat_window.cpp
// for navigability. These implement ChatWindow:: members declared in
// chat_window.h and share the class's private state like any other method.

#include "chat_window.h"

#include <string>
#include <vector>

#include <Alert.h>
#include <Autolock.h>
#include <ListView.h>
#include <ScrollView.h>
#include <SplitView.h>

#include "gui_widgets.h"     // SessionItem, RenameModal, SessionListView,
                             // SessionWindow
#include "session_store.h"

// ---------------------------------------------------------------------------
// Session window
// ---------------------------------------------------------------------------

// View ▸ Sessions: create the floating session window on first use, then
// toggle its visibility. The list is repopulated each time it is revealed so
// it reflects sessions saved since it was last shown.
void ChatWindow::_ToggleSessionList()
{
	if (!fSessionWindow) {
		// Lazily build the standalone window. It targets this ChatWindow, so
		// the New/Open/Rename/Delete messages land in this handler and reuse
		// the existing _Load/_Delete/_RenameSelectedSession logic. Its list
		// becomes fSessionList (the sidebar's old member).
		fSessionWindow = new SessionWindow(this, this);
		fSessionList   = fSessionWindow->List();
	}

	if (fSessionWindow->IsHidden()) {
		_RefreshSessionList();
		fSessionWindow->ShowNear(this);
	} else {
		fSessionWindow->Hide();
	}
}

// Repopulate the list from the BFS session store, newest first. Marks the
// row matching the currently-open session (_Session()->SessionPath()) as selected. Safe
// to call before the window has ever been opened (no-op when fSessionList is
// still null).
void ChatWindow::_RefreshSessionList()
{
	if (!fSessionList) return;

	// The list lives in the SessionWindow's looper; lock it while we mutate
	// its items from this (the ChatWindow) thread.
	BAutolock listLock(fSessionList->Looper());

	// Clear existing items.
	for (int32 i = fSessionList->CountItems() - 1; i >= 0; --i)
		delete fSessionList->RemoveItem(i);

	const std::vector<session::SessionInfo> sessions = session::List();
	int32 selectIdx = -1;
	for (size_t i = 0; i < sessions.size(); ++i) {
		const session::SessionInfo& s = sessions[i];
		std::string label = s.title.empty() ? "(untitled)" : s.title;
		if (s.turns > 0) label += "  (" + std::to_string(s.turns) + ")";
		fSessionList->AddItem(new SessionItem(label, s.path,
			s.title.empty() ? "" : s.title));
		if (!_Session()->SessionPath().empty() && s.path == _Session()->SessionPath())
			selectIdx = static_cast<int32>(i);
	}
	if (selectIdx >= 0) fSessionList->Select(selectIdx);
}

void ChatWindow::_LoadSelectedSession()
{
	if (!fSessionList) return;
	BAutolock listLock(fSessionList->Looper());
	// Loading is a single-session action. If several rows are selected
	// (multi-select for bulk delete), don't guess — require exactly one.
	if (fSessionList->CountItems() == 0) return;
	int32 selCount = 0;
	int32 only     = -1;
	for (int32 i = 0; i < fSessionList->CountItems(); ++i) {
		if (fSessionList->IsItemSelected(i)) { ++selCount; only = i; }
	}
	if (selCount != 1) return;
	SessionItem* item = dynamic_cast<SessionItem*>(fSessionList->ItemAt(only));
	if (!item) return;
	// LoadSession replays the conversation into the tab's transcript and
	// sets the session path; the tab posts MSG_TAB_STATE so this window
	// resyncs its title, settings dialog and model checkmark.
	if (_Tab() != nullptr) _Tab()->LoadSession(item->Path());
}

void ChatWindow::_DeleteSelectedSession()
{
	if (!fSessionList) return;

	// Collect the paths of every selected row (multi-select).
	std::vector<std::string> paths;
	{
		BAutolock listLock(fSessionList->Looper());
		for (int32 i = 0; i < fSessionList->CountItems(); ++i) {
			if (!fSessionList->IsItemSelected(i)) continue;
			SessionItem* item = dynamic_cast<SessionItem*>(fSessionList->ItemAt(i));
			if (item) paths.push_back(item->Path());
		}
	}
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
		if (session::Delete(path)) {
			// If we deleted the open session, detach so the next save
			// makes a fresh file rather than recreating the deleted one.
			if (_Session()->SessionPath() == path) _Session()->SetSessionPath("");
		}
	}
	_RefreshSessionList();
}

void ChatWindow::_RenameSelectedSession()
{
	if (!fSessionList) return;
	// Rename is a single-row action — require exactly one selection.
	int32 selCount = 0, only = -1;
	std::string itemPath, current;
	{
		BAutolock listLock(fSessionList->Looper());
		for (int32 i = 0; i < fSessionList->CountItems(); ++i)
			if (fSessionList->IsItemSelected(i)) { ++selCount; only = i; }
		if (selCount != 1) return;

		SessionItem* item = dynamic_cast<SessionItem*>(fSessionList->ItemAt(only));
		if (!item) return;
		itemPath = item->Path();
		current  = item->Title();
	}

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
		// If we renamed the currently-open session, keep _Session()->Topic() in
		// sync so the next auto-save doesn't overwrite the new title.
		if (itemPath == _Session()->SessionPath()) _Session()->SetTopic(name);
		_RefreshSessionList();
	}
}

// ---------------------------------------------------------------------------
