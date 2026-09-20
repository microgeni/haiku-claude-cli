#ifndef HAIKU_CLAUDE_CLI_PROJECT_TREE_H
#define HAIKU_CLAUDE_CLI_PROJECT_TREE_H

#include <set>
#include <string>
#include <vector>

#include <OutlineListView.h>
#include <StringItem.h>

#include "session_store.h"

// ProjectTreeView — the docked left sidebar of a project window, in the
// shape of Genio's project tree. One root per window (the window IS the
// project), with the project's saved conversations grouped by date beneath
// it:
//
//   ▾ haiku-claude-cli
//     ▾ Conversations
//       ▾ Today
//           Per-project session browser      ← bold = open in a tab
//           Model menu and token bar
//       ▸ Yesterday
//       ▸ Earlier
//
// Double-click (or Enter) opens the conversation in a tab; right-click gives
// Open / Rename / Delete. Headings toggle on click and are never selected.
// A Files branch is planned to sit alongside Conversations (docs/TABS_PLAN.md
// §12), which is why the root exists rather than the tree starting at the
// date groups.
//
// The view is passive: it posts gui::MSG_SESSION_* to `target` (the owning
// ChatWindow) and exposes the selection, so the existing open/rename/delete
// handlers keep working unchanged. It never touches the session store or
// the tabs itself.

// A saved conversation. Drawn bold while open in a tab so the tree doubles
// as an overview of what is open, not just what exists.
class SessionTreeItem : public BStringItem {
public:
	SessionTreeItem(const std::string& title, const std::string& path,
	                int turns);

	const std::string& Path()  const { return fPath; }
	const std::string& Title() const { return fTitle; }
	void SetOpen(bool open)          { fOpen = open; }
	bool IsOpen() const              { return fOpen; }

	void DrawItem(BView* owner, BRect frame, bool complete) override;

private:
	std::string fPath;
	std::string fTitle;   // raw title, without the "  (N)" turn suffix
	bool        fOpen = false;
};

// A heading: the project root, "Conversations", or a date bucket. Bold,
// never drawn selected, and clicking anywhere on it toggles the branch.
class TreeGroupItem : public BStringItem {
public:
	TreeGroupItem(const std::string& label, uint32 level, bool expanded);
	void DrawItem(BView* owner, BRect frame, bool complete) override;
};

class ProjectTreeView : public BOutlineListView {
public:
	explicit ProjectTreeView(BHandler* target);

	// The root label. The window passes the project's leaf name, or empty
	// when no project is set (the root then reads "No project").
	void SetProjectName(const std::string& leaf);

	// Replace the conversation branch. The caller has already filtered
	// to this project; the tree only buckets by date and renders.
	void SetSessions(const std::vector<session::SessionInfo>& sessions);

	// Re-mark which conversations are open in a tab and which is in front,
	// without rebuilding. Cheap enough to call on every tab switch.
	void SetOpenSessions(const std::set<std::string>& openPaths,
	                     const std::string& frontPath);

	// Paths of every selected conversation (headings are skipped), for
	// the multi-select Delete. Empty when nothing relevant is selected.
	std::vector<std::string> SelectedPaths() const;

	// Exactly one selected conversation, for Open and Rename. False if the
	// selection is empty, a heading, or more than one row.
	bool SelectedSession(std::string& path, std::string& title) const;

	// Right-click context menu on a conversation; heading click toggles.
	void MouseDown(BPoint where) override;

private:
	void _Rebuild();

	BHandler*                         fTarget = nullptr;
	std::string                       fProjectName;
	std::vector<session::SessionInfo> fSessions;
	std::set<std::string>             fOpen;
	std::string                       fFront;
};

#endif // HAIKU_CLAUDE_CLI_PROJECT_TREE_H
