#ifndef HAIKU_CLAUDE_CLI_PROJECT_TREE_H
#define HAIKU_CLAUDE_CLI_PROJECT_TREE_H

#include <set>
#include <string>
#include <vector>

#include <OutlineListView.h>
#include <StringItem.h>

#include "board.h"
#include "session_store.h"

class BBitmap;

// ProjectTreeView — the docked left sidebar of a project window, in the
// shape of Genio's project tree. One root per window (the window IS the
// project). Beneath it, the project's team — one heading per role, where a
// role is an agent definition (agents.h: .claude/agents/*.md or the user
// library) — with the conversations held in each role, then the
// conversations not yet assigned to any role, grouped by date:
//
//   ▾ haiku-claude-cli
//     ▾ Team
//       ▾ ▌Architect                       ← role; stripe = its colour
//           Session layout review          ← bold = open in a tab
//       ▾ ▌QA
//           (none yet)
//     ▾ Unassigned
//       ▾ Today
//           Per-project session browser
//       ▸ Earlier
//
// Double-click (or Enter) on a conversation opens it in a tab; on a role
// it starts a new conversation in that role. Right-click gives the same
// plus Rename / Delete. Headings toggle on click and are never selected.
// A Files branch is planned beside Team (docs/TABS_PLAN.md §12), which is
// why the root exists rather than the tree starting at the roles.
//
// The view is passive: it posts gui::MSG_SESSION_* / MSG_NEW_ROLE_SESSION
// to `target` (the owning ChatWindow) and exposes the selection, so the
// window's handlers do the work. It never touches the session store, the
// agent registry or the tabs itself.

// What the tree needs to know about a role: enough to label it and draw
// its stripe. Decoupled from agents::Agent so the widget does not depend
// on the registry.
struct RoleInfo {
	std::string name;
	std::string color;   // "#rrggbb" or a Claude Code colour name; "" = none
	std::string title;   // job title for display; "" = show the name
};

// A saved conversation — or, when it has a person name, a team member.
// Drawn bold while open in a tab so the tree doubles as an overview of
// what is open. A person's row leads with their avatar: the stored
// picture if one was chosen, else initials on a disc in the role colour.
class SessionTreeItem : public BStringItem {
public:
	SessionTreeItem(const session::SessionInfo& info, uint32 level,
	                const rgb_color* roleColor);
	~SessionTreeItem() override;

	const std::string& Path()   const { return fPath; }
	const std::string& Title()  const { return fTitle; }
	const std::string& Person() const { return fPerson; }
	void SetOpen(bool open)           { fOpen = open; }
	bool IsOpen() const               { return fOpen; }

	// "Waiting on you" — the conversation's turn is parked on an
	// unanswered prompt (docs/TABS_PLAN.md §13.4a). The tree is the only
	// complete surface for this: the waiting tab may be scrolled out of
	// the strip, in another window, or not open at all.
	void SetWaiting(bool waiting)     { fWaiting = waiting; }
	bool IsWaiting() const            { return fWaiting; }

	void DrawItem(BView* owner, BRect frame, bool complete) override;

private:
	std::string fPath;
	std::string fTitle;    // raw title, without the "  (N)" turn suffix
	std::string fPerson;   // "" for a conversation that is not a person
	rgb_color   fColor;
	bool        fHasColor = false;
	BBitmap*    fPicture  = nullptr;   // owned; nullptr = draw initials
	bool        fOpen     = false;
	bool        fWaiting  = false;
};

// A heading: the project root, "Team", "Unassigned", or a date bucket.
// Bold, never drawn selected, and clicking anywhere on it toggles the
// branch.
class TreeGroupItem : public BStringItem {
public:
	TreeGroupItem(const std::string& label, uint32 level, bool expanded);
	void DrawItem(BView* owner, BRect frame, bool complete) override;
};

// A role heading: a group item that also knows which role it is and draws
// the role's colour as a stripe on its left edge. Double-click starts a
// new conversation in the role.
class RoleTreeItem : public TreeGroupItem {
public:
	RoleTreeItem(const RoleInfo& role, uint32 level, bool expanded);
	const std::string& RoleName() const { return fRole; }
	void DrawItem(BView* owner, BRect frame, bool complete) override;
private:
	std::string fRole;
	rgb_color   fColor;
	bool        fHasColor = false;
};

// A task on the board. The row reads "title  → assignee  (from)"; a task
// being run right now is drawn bold, like an open person.
class TaskTreeItem : public BStringItem {
public:
	TaskTreeItem(const board::Task& task, uint32 level);
	const std::string& Path() const { return fPath; }
	board::Status Status() const    { return fStatus; }
	void SetRunning(bool on)        { fRunning = on; }
	void DrawItem(BView* owner, BRect frame, bool complete) override;
private:
	std::string   fPath;
	board::Status fStatus;
	bool          fRunning = false;
};

class ProjectTreeView : public BOutlineListView {
public:
	explicit ProjectTreeView(BHandler* target);

	// The root label. The window passes the project's leaf name, or empty
	// when no project is set (the root then reads "No project").
	void SetProjectName(const std::string& leaf);

	// Replace the team and its conversations. The caller has already
	// filtered sessions to this project; the tree groups by role (a
	// session's role names one of `roles`, else it is unassigned) and
	// buckets the unassigned pile by date.
	void SetTeam(const std::vector<RoleInfo>& roles,
	             const std::vector<session::SessionInfo>& sessions);

	// Replace the Board branch. `running` are the paths of tasks whose
	// delegated turn is in progress.
	void SetBoard(const std::vector<board::Task>& tasks,
	              const std::set<std::string>& running);

	// Paths of every selected task (people and headings skipped).
	std::vector<std::string> SelectedTasks() const;

	// Re-mark which conversations are open in a tab and which is in front,
	// without rebuilding. Cheap enough to call on every tab switch.
	void SetOpenSessions(const std::set<std::string>& openPaths,
	                     const std::string& frontPath);

	// Re-mark which conversations are parked on an unanswered prompt
	// (docs/TABS_PLAN.md §13.4a). Separate from SetOpenSessions because
	// it must not disturb the selection: SetOpenSessions follows the front
	// tab with the selection, and a background tab starting to wait is
	// precisely when the user must not be yanked somewhere else.
	void SetWaitingSessions(const std::set<std::string>& waitingPaths);

	// Paths of every selected conversation (headings are skipped), for
	// the multi-select Delete. Empty when nothing relevant is selected.
	std::vector<std::string> SelectedPaths() const;

	// Exactly one selected conversation, for Open and Rename. False if the
	// selection is empty, a heading, or more than one row.
	bool SelectedSession(std::string& path, std::string& title) const;

	// Right-click context menu on a conversation or role; heading click
	// toggles; double-click on a role starts a conversation in it.
	void MouseDown(BPoint where) override;

private:
	void _Rebuild();

	BHandler*                         fTarget = nullptr;
	std::string                       fProjectName;
	std::vector<RoleInfo>             fRoles;
	std::vector<session::SessionInfo> fSessions;
	std::vector<board::Task>          fTasks;
	std::set<std::string>             fRunning;
	std::set<std::string>             fOpen;
	std::string                       fFront;
};

#endif // HAIKU_CLAUDE_CLI_PROJECT_TREE_H
