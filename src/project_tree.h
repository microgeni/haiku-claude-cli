#ifndef HAIKU_CLAUDE_CLI_PROJECT_TREE_H
#define HAIKU_CLAUDE_CLI_PROJECT_TREE_H

#include <map>
#include <set>
#include <string>

#include "bench.h"
#include <vector>

#include <OutlineListView.h>
#include <StringItem.h>

#include "session_store.h"

class BBitmap;
class BTextToolTip;
class BToolTip;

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
//     ▾ Views
//         ▦ Board                          ← the project's own views
//         ▤ Activity
//         ▥ Reports
//         ◕ Scheduled Jobs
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

	// A turn is running in this row's conversation. Drawn as the same
	// breathing green dot the tab strip uses, so "breathing = working"
	// is one vocabulary wherever a colleague appears.
	void SetBusy(bool busy)           { fBusy = busy; }
	bool IsBusy() const               { return fBusy; }

	// Unread messages from this person on the board — the count the
	// activity feed would show in bold. Draws the row bold with a
	// trailing count, the way a chat client's contact list does.
	void SetUnread(int n)             { fUnread = n; }
	int  Unread() const               { return fUnread; }

	void DrawItem(BView* owner, BRect frame, bool complete) override;

private:
	std::string fPath;
	bool        fBusy = false;
	std::string fTitle;    // raw title, without the "  (N)" turn suffix
	std::string fPerson;   // "" for a conversation that is not a person
	rgb_color   fColor;
	bool        fHasColor = false;
	BBitmap*    fPicture  = nullptr;   // owned; nullptr = draw initials
	bool        fOpen     = false;
	bool        fWaiting  = false;
	int         fUnread   = 0;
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

// A row that opens one of the project's own views — the board, the
// activity feed — rather than a conversation. Leads with the view's
// glyph, the same mark the tab strip draws for it, so the row and the tab
// it opens are recognisably the same thing.
//
// Acts on a single click, unlike a conversation, which needs a double.
// A view row has nothing else it could mean, and opening a view is
// idempotent (an already-open tab is simply selected), so a stray click
// costs nothing. Never drawn selected, for the same reason a heading is
// not: it is a button, not something Open or Delete could act on.
class ViewTreeItem : public BStringItem {
public:
	// Which mark to draw at the leading edge. kNoGlyph leaves the row as
	// text alone, for a view that has no mark of its own yet.
	enum Glyph { kNoGlyph, kBoardGlyph, kActivityGlyph, kReportsGlyph,
	             kScheduleGlyph, kDocsGlyph, kUsageGlyph };

	ViewTreeItem(const std::string& label, uint32 level, uint32 command,
	             Glyph glyph = kNoGlyph);
	uint32 Command() const { return fCommand; }
	void DrawItem(BView* owner, BRect frame, bool complete) override;

private:
	uint32 fCommand;
	Glyph  fGlyph;
};

// One test bench and whether it is free (bench.h): a coloured dot, the
// name, and a short summary ("In use — Maja Rosén · T139 · 28 min left").
// The full bench-claim line is the row's tooltip. Read-only: nothing here
// takes or releases a claim. Never drawn selected, like a view row.
class BenchTreeItem : public BStringItem {
public:
	BenchTreeItem(const bench::Status& status, uint32 level);
	void SetStatus(const bench::Status& status) { fStatus = status; }
	const bench::Status& Status() const { return fStatus; }
	void DrawItem(BView* owner, BRect frame, bool complete) override;

private:
	bench::Status fStatus;
};

class ProjectTreeView : public BOutlineListView {
public:
	explicit ProjectTreeView(BHandler* target);
	~ProjectTreeView() override;

	// The project's benches (.claude/benches) and their last-known state.
	// Updates rows in place when the same benches are listed — a probe
	// round every minute must not disturb selection or scroll — and
	// rebuilds only when the list itself changed. Empty = no Benches branch.
	void SetBenches(const std::vector<bench::Status>& benches);

	// The bench-claim line of a bench row, as its tooltip.
	bool GetToolTipAt(BPoint point, BToolTip** tip) override;

	// The root label. The window passes the project's leaf name, or empty
	// when no project is set (the root then reads "No project").
	void SetProjectName(const std::string& leaf);

	// Replace the team and its conversations. The caller has already
	// filtered sessions to this project; the tree groups by role (a
	// session's role names one of `roles`, else it is unassigned) and
	// buckets the unassigned pile by date.
	void SetTeam(const std::vector<RoleInfo>& roles,
	             const std::vector<session::SessionInfo>& sessions);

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

	// The conversations with a turn in flight. Called on every beat of
	// the tab strip's pulse (ClaudeTabView::UpdateBusyTabs), which is
	// what animates the dots: each call advances the shared phase and
	// repaints the busy rows. An empty set on the final beat clears
	// them — the tree needs no timer of its own.
	void SetBusySessions(const std::set<std::string>& busyPaths);

	// Unread messages per person, from the board. Bolds the row and draws
	// the count, the way a chat client's contact list does. Updates in
	// place like SetWaitingSessions — no rebuild, no selection change.
	void SetUnreadByPerson(const std::map<std::string, int>& unread);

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
	std::set<std::string>             fOpen;
	std::string                       fFront;
	std::vector<bench::Status>        fBenches;
	BTextToolTip*                     fBenchTip = nullptr;
};

#endif // HAIKU_CLAUDE_CLI_PROJECT_TREE_H
