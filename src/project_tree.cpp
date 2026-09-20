// project_tree.cpp — the docked project sidebar (see project_tree.h).

#include "project_tree.h"

#include <cstdlib>
#include <ctime>
#include <map>

#include <Font.h>
#include <InterfaceDefs.h>
#include <MenuItem.h>
#include <Message.h>
#include <PopUpMenu.h>
#include <Window.h>

#include "gui_messages.h"

namespace {

// Outline levels. A Files branch would sit at kLevelBranch beside Team,
// its folders below, which is why the numbering starts at the root.
const uint32 kLevelRoot        = 0;
const uint32 kLevelBranch      = 1;   // Team, Unassigned
const uint32 kLevelRole        = 2;   // one per role
const uint32 kLevelRoleSession = 3;   // conversations in a role
const uint32 kLevelBucket      = 2;   // date buckets under Unassigned
const uint32 kLevelLooseSession = 3;  // conversations under a bucket

const float kStripeWidth = 3.0f;

// Local midnight today, the pivot for the date buckets.
time_t TodayStart()
{
	const time_t now = std::time(nullptr);
	struct tm lt;
	localtime_r(&now, &lt);
	lt.tm_hour = 0;
	lt.tm_min  = 0;
	lt.tm_sec  = 0;
	return std::mktime(&lt);
}

// Which date heading a session belongs under. Sessions with no timestamp
// (pre-attribute files) fall through to "Earlier", which is where the
// newest-first sort already puts them.
const char* BucketFor(time_t when, time_t todayStart)
{
	const time_t day = 24 * 60 * 60;
	if (when >= todayStart)           return "Today";
	if (when >= todayStart - day)     return "Yesterday";
	if (when >= todayStart - 6 * day) return "This week";
	return "Earlier";
}

// Text baseline that centres the font's ascent/descent block in `frame`.
float BaselineIn(const BRect& frame, const BFont& font)
{
	font_height fh;
	font.GetHeight(&fh);
	const float textH = fh.ascent + fh.descent;
	return frame.top + (frame.Height() - textH) / 2.0f + fh.ascent;
}

// Parse a role colour: "#rrggbb", or one of the colour names Claude Code
// accepts in agent frontmatter. Returns false for anything else, in which
// case the role simply has no stripe.
bool ParseColor(const std::string& spec, rgb_color& out)
{
	if (spec.size() == 7 && spec[0] == '#') {
		char* end = nullptr;
		const long v = std::strtol(spec.c_str() + 1, &end, 16);
		if (end == nullptr || *end != '\0') return false;
		out = { static_cast<uint8>((v >> 16) & 0xFF),
		        static_cast<uint8>((v >>  8) & 0xFF),
		        static_cast<uint8>( v        & 0xFF), 255 };
		return true;
	}
	static const std::map<std::string, rgb_color> named = {
		{ "red",    { 220,  70,  70, 255 } },
		{ "blue",   {  80, 130, 230, 255 } },
		{ "green",  {  70, 180, 100, 255 } },
		{ "yellow", { 230, 190,  50, 255 } },
		{ "purple", { 150,  90, 210, 255 } },
		{ "orange", { 240, 140,  50, 255 } },
		{ "pink",   { 230, 100, 170, 255 } },
		{ "cyan",   {  60, 180, 200, 255 } },
	};
	const auto it = named.find(spec);
	if (it == named.end()) return false;
	out = it->second;
	return true;
}

} // namespace


// ---------------------------------------------------------------------------
// SessionTreeItem
// ---------------------------------------------------------------------------

SessionTreeItem::SessionTreeItem(const std::string& title,
                                 const std::string& path, int turns,
                                 uint32 level)
	:
	BStringItem("", level, false),
	fPath(path),
	fTitle(title)
{
	std::string label = title.empty() ? "(untitled)" : title;
	if (turns > 0) label += "  (" + std::to_string(turns) + ")";
	SetText(label.c_str());
}

void
SessionTreeItem::DrawItem(BView* owner, BRect frame, bool complete)
{
	// BStringItem already handles selection highlight and enabled state
	// with the owner's current font, so only the weight needs swapping.
	if (fOpen) {
		BFont bold(be_bold_font);
		owner->SetFont(&bold);
		BStringItem::DrawItem(owner, frame, complete);
		owner->SetFont(be_plain_font);
	} else {
		BStringItem::DrawItem(owner, frame, complete);
	}
}


// ---------------------------------------------------------------------------
// TreeGroupItem
// ---------------------------------------------------------------------------

TreeGroupItem::TreeGroupItem(const std::string& label, uint32 level,
                             bool expanded)
	:
	BStringItem(label.c_str(), level, expanded)
{
}

void
TreeGroupItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
{
	// Always repaint the background ourselves, ignoring IsSelected(): a
	// heading may end up in the selection (keyboard navigation walks
	// through it) but must never look selected, or it reads as a target
	// for Open/Delete, which it is not.
	const rgb_color bg = ui_color(B_LIST_BACKGROUND_COLOR);
	owner->SetHighColor(bg);
	owner->SetLowColor(bg);
	owner->FillRect(frame);

	BFont bold(be_bold_font);
	owner->SetFont(&bold);
	owner->SetHighColor(ui_color(B_LIST_ITEM_TEXT_COLOR));
	owner->MovePenTo(frame.left + 4.0f, BaselineIn(frame, bold));
	owner->DrawString(Text());
	owner->SetFont(be_plain_font);
}


// ---------------------------------------------------------------------------
// RoleTreeItem
// ---------------------------------------------------------------------------

RoleTreeItem::RoleTreeItem(const RoleInfo& role, uint32 level, bool expanded)
	:
	TreeGroupItem(role.name, level, expanded),
	fRole(role.name)
{
	fHasColor = ParseColor(role.color, fColor);
}

void
RoleTreeItem::DrawItem(BView* owner, BRect frame, bool complete)
{
	if (!fHasColor) {
		TreeGroupItem::DrawItem(owner, frame, complete);
		return;
	}
	// Stripe on the left edge, then the heading shifted past it. The stripe
	// is the role's identity across the UI (tab strip later), so it is a
	// thin bar rather than a tint that would fight the selection colour.
	BRect stripe = frame;
	stripe.right = stripe.left + kStripeWidth;
	BRect rest = frame;
	rest.left = stripe.right + 1.0f;
	TreeGroupItem::DrawItem(owner, rest, complete);
	owner->SetHighColor(fColor);
	owner->FillRect(stripe);
}


// ---------------------------------------------------------------------------
// ProjectTreeView
// ---------------------------------------------------------------------------

ProjectTreeView::ProjectTreeView(BHandler* target)
	:
	BOutlineListView("projecttree", B_MULTIPLE_SELECTION_LIST),
	fTarget(target)
{
	// Enter / double-click on a conversation is "open". The window's
	// handler reads the selection back through SelectedSession(), so a
	// heading that somehow gets invoked is harmless — it is not a session.
	// Double-click on a ROLE is handled in MouseDown, since roles are
	// never selected.
	SetInvocationMessage(new BMessage(gui::MSG_SESSION_SELECT));
	SetTarget(target);
	SetExplicitMinSize(BSize(140.0f, B_SIZE_UNSET));
}

void
ProjectTreeView::SetProjectName(const std::string& leaf)
{
	if (fProjectName == leaf) return;
	fProjectName = leaf;
	_Rebuild();
}

void
ProjectTreeView::SetTeam(const std::vector<RoleInfo>& roles,
                         const std::vector<session::SessionInfo>& sessions)
{
	fRoles    = roles;
	fSessions = sessions;
	_Rebuild();
}

void
ProjectTreeView::SetOpenSessions(const std::set<std::string>& openPaths,
                                 const std::string& frontPath)
{
	const bool frontChanged = (frontPath != fFront);
	fOpen  = openPaths;
	fFront = frontPath;

	for (int32 i = 0; i < FullListCountItems(); ++i) {
		SessionTreeItem* item = dynamic_cast<SessionTreeItem*>(FullListItemAt(i));
		if (item == nullptr) continue;
		const bool open = fOpen.count(item->Path()) > 0;
		if (open != item->IsOpen()) {
			item->SetOpen(open);
			const int32 visible = IndexOf(item);
			if (visible >= 0) InvalidateItem(visible);   // -1 = in a collapsed branch
		}
		// Follow the front tab with the selection, but only when the front
		// actually moved: re-marking on every turn must not stomp a
		// multi-selection the user is building for Delete.
		if (frontChanged && open && item->Path() == fFront) {
			const int32 visible = IndexOf(item);
			if (visible >= 0) {
				Select(visible);
				ScrollToSelection();
			}
		}
	}
}

std::vector<std::string>
ProjectTreeView::SelectedPaths() const
{
	std::vector<std::string> paths;
	int32 index = 0;
	for (int32 n = 0; (index = CurrentSelection(n)) >= 0; ++n) {
		const SessionTreeItem* item =
			dynamic_cast<const SessionTreeItem*>(ItemAt(index));
		if (item != nullptr) paths.push_back(item->Path());
	}
	return paths;
}

bool
ProjectTreeView::SelectedSession(std::string& path, std::string& title) const
{
	const SessionTreeItem* only = nullptr;
	int32 index = 0;
	for (int32 n = 0; (index = CurrentSelection(n)) >= 0; ++n) {
		const SessionTreeItem* item =
			dynamic_cast<const SessionTreeItem*>(ItemAt(index));
		if (item == nullptr) continue;      // headings do not count
		if (only != nullptr) return false;  // more than one
		only = item;
	}
	if (only == nullptr) return false;
	path  = only->Path();
	title = only->Title();
	return true;
}

void
ProjectTreeView::MouseDown(BPoint where)
{
	uint32 buttons = 0;
	int32  clicks  = 1;
	if (Window() != nullptr) {
		if (BMessage* msg = Window()->CurrentMessage()) {
			msg->FindInt32("buttons", reinterpret_cast<int32*>(&buttons));
			msg->FindInt32("clicks", &clicks);
		}
	}

	const int32 index = IndexOf(where);
	BListItem* item = (index >= 0) ? ItemAt(index) : nullptr;

	// A role heading: double-click starts a conversation in it, right-click
	// offers the same, single-click toggles like any heading.
	if (RoleTreeItem* role = dynamic_cast<RoleTreeItem*>(item)) {
		auto newInRole = [&]() {
			BMessage msg(gui::MSG_NEW_ROLE_SESSION);
			msg.AddString("role", role->RoleName().c_str());
			BMessenger(fTarget).SendMessage(&msg);
		};
		if (buttons & B_SECONDARY_MOUSE_BUTTON) {
			BPopUpMenu* menu = new BPopUpMenu("rolectx", false, false);
			BMessage* m = new BMessage(gui::MSG_NEW_ROLE_SESSION);
			m->AddString("role", role->RoleName().c_str());
			menu->AddItem(new BMenuItem(
				("New conversation as " + role->RoleName()).c_str(), m));
			menu->SetTargetForItems(fTarget);
			BPoint screen = where;
			ConvertToScreen(&screen);
			menu->Go(screen, true, true, true);
			return;
		}
		if (clicks >= 2) { newInRole(); return; }
		if (buttons & B_PRIMARY_MOUSE_BUTTON) {
			if (item->IsExpanded()) Collapse(item);
			else                    Expand(item);
		}
		return;
	}

	// Any other heading toggles its branch wherever it is clicked, not
	// only on the latch. It is never selected.
	if (dynamic_cast<TreeGroupItem*>(item) != nullptr) {
		if (buttons & B_PRIMARY_MOUSE_BUTTON) {
			if (item->IsExpanded()) Collapse(item);
			else                    Expand(item);
		}
		return;
	}

	if ((buttons & B_SECONDARY_MOUSE_BUTTON)
	    && dynamic_cast<SessionTreeItem*>(item) != nullptr) {
		// Right-clicking a row outside the current selection makes it the
		// sole selection (Tracker-like), so the menu acts on what was hit.
		if (!IsItemSelected(index)) Select(index);

		BPopUpMenu* menu = new BPopUpMenu("ctx", false, false);
		menu->AddItem(new BMenuItem("Open",
			new BMessage(gui::MSG_SESSION_SELECT)));
		menu->AddItem(new BMenuItem("Rename\xE2\x80\xA6",
			new BMessage(gui::MSG_SESSION_RENAME)));
		menu->AddSeparatorItem();
		menu->AddItem(new BMenuItem("Delete",
			new BMessage(gui::MSG_SESSION_DELETE)));
		menu->SetTargetForItems(fTarget);

		BPoint screen = where;
		ConvertToScreen(&screen);
		menu->Go(screen, true, true, true);
		return;
	}

	BOutlineListView::MouseDown(where);
}

void
ProjectTreeView::_Rebuild()
{
	// Remember which headings the user collapsed so a refresh (which
	// happens after every turn) does not keep springing them open.
	std::set<std::string> collapsed;
	std::vector<BListItem*> old;
	for (int32 i = 0; i < FullListCountItems(); ++i) {
		BListItem* item = FullListItemAt(i);
		old.push_back(item);
		if (dynamic_cast<TreeGroupItem*>(item) != nullptr && !item->IsExpanded())
			collapsed.insert(static_cast<BStringItem*>(item)->Text());
	}
	MakeEmpty();
	for (BListItem* item : old) delete item;

	auto addSession = [&](const session::SessionInfo& s, uint32 level) {
		SessionTreeItem* item = new SessionTreeItem(s.title, s.path, s.turns, level);
		item->SetOpen(fOpen.count(s.path) > 0);
		AddItem(item);
	};
	auto heading = [&](const std::string& label, uint32 level) {
		AddItem(new TreeGroupItem(label, level, collapsed.count(label) == 0));
	};

	heading(fProjectName.empty() ? "No project" : fProjectName, kLevelRoot);

	// Team: one heading per role, its conversations beneath, newest first
	// (fSessions arrives sorted). A role with no conversations still
	// appears — that is how you start the first one.
	heading("Team", kLevelBranch);
	std::set<std::string> knownRoles;
	for (const RoleInfo& role : fRoles) {
		knownRoles.insert(role.name);
		AddItem(new RoleTreeItem(role, kLevelRole, collapsed.count(role.name) == 0));
		for (const session::SessionInfo& s : fSessions)
			if (s.role == role.name) addSession(s, kLevelRoleSession);
	}

	// Unassigned: no role, or a role whose definition is gone. Bucketed by
	// date because this pile is large and anonymous (every session from
	// before roles existed), where a role's conversations are few and
	// named. Emitting a bucket heading each time the bucket changes yields
	// Today → Yesterday → This week → Earlier without a second pass.
	heading("Unassigned", kLevelBranch);
	const time_t today = TodayStart();
	std::string bucket;
	for (const session::SessionInfo& s : fSessions) {
		if (!s.role.empty() && knownRoles.count(s.role) > 0) continue;
		const time_t when = s.modified ? s.modified : s.created;
		const std::string b = BucketFor(when, today);
		if (b != bucket) {
			bucket = b;
			heading(bucket, kLevelBucket);
		}
		addSession(s, kLevelLooseSession);
	}
}
