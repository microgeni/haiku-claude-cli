// project_tree.cpp — the docked project sidebar (see project_tree.h).

#include "project_tree.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <map>

#include <Bitmap.h>
#include <Font.h>
#include <InterfaceDefs.h>
#include <MenuItem.h>
#include <Message.h>
#include <PopUpMenu.h>
#include <Window.h>

#include "avatar.h"
#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "gui_widgets.h"

namespace {

// Outline levels. A Files branch would sit at kLevelBranch beside Team,
// its folders below, which is why the numbering starts at the root.
const uint32 kLevelRoot        = 0;
const uint32 kLevelBranch      = 1;   // Team, Views, Unassigned
const uint32 kLevelRole        = 2;   // one per role
const uint32 kLevelRoleSession = 3;   // conversations in a role
const uint32 kLevelView        = 2;   // Board, Activity under Views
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

} // namespace


// ---------------------------------------------------------------------------
// SessionTreeItem
// ---------------------------------------------------------------------------

SessionTreeItem::SessionTreeItem(const session::SessionInfo& info,
                                 uint32 level, const rgb_color* roleColor)
	:
	BStringItem("", level, false),
	fPath(info.path),
	fTitle(info.title),
	fPerson(info.person)
{
	// "Anna Lindqvist  (14)": a person is named, not described — what was
	// last discussed is noise next to a name. A conversation that is not a
	// person has only its title, so that is what it shows.
	std::string label;
	if (!fPerson.empty()) {
		label = fPerson;
	} else {
		label = fTitle.empty() ? "(untitled)" : fTitle;
	}
	if (info.turns > 0) label += "  (" + std::to_string(info.turns) + ")";
	SetText(label.c_str());

	if (roleColor != nullptr) {
		fColor    = *roleColor;
		fHasColor = true;
	} else {
		fColor = ui_color(B_CONTROL_HIGHLIGHT_COLOR);
	}
	// Only a person has a face, and in the tree it is always initials on a
	// disc in the role colour — never their picture. The picture belongs to
	// the identity bar, which has the room to make it worth looking at; at
	// 16px a photo is mud, while two letters in a known colour still read.
	// fPicture therefore stays null here and DrawItem falls through to
	// avatar::DrawInitials.
}

SessionTreeItem::~SessionTreeItem()
{
	delete fPicture;
}

void
SessionTreeItem::DrawItem(BView* owner, BRect frame, bool complete)
{
	BRect textFrame = frame;
	if (!fPerson.empty()) {
		// Avatar on the left, square, a hair shorter than the row.
		const float side = frame.Height() - 2.0f;
		BRect face(frame.left + 2.0f, frame.top + 1.0f,
		           frame.left + 2.0f + side, frame.top + 1.0f + side);
		textFrame.left = face.right + 4.0f;

		// Background under the avatar ourselves: BStringItem paints only
		// the frame it is given, and the highlight must run the full row.
		rgb_color bg = IsSelected()
			? ui_color(B_LIST_SELECTED_BACKGROUND_COLOR)
			: ui_color(B_LIST_BACKGROUND_COLOR);
		owner->SetHighColor(bg);
		owner->SetLowColor(bg);
		BRect left = frame;
		left.right = textFrame.left;
		owner->FillRect(left);

		if (fPicture != nullptr) {
			owner->SetDrawingMode(B_OP_ALPHA);
			owner->DrawBitmap(fPicture, fPicture->Bounds(), face,
			                  B_FILTER_BITMAP_BILINEAR);
			owner->SetDrawingMode(B_OP_COPY);
		} else {
			avatar::DrawInitials(owner, face, fPerson, fColor);
			owner->SetDrawingMode(B_OP_COPY);
		}
	}

	// BStringItem handles selection highlight and enabled state with the
	// owner's current font, so only the weight needs swapping. Bold means
	// either "open in a tab" or "has something unread" — both are "this
	// row wants your attention", and a row can be both at once.
	if (fOpen || fUnread > 0) {
		BFont bold(be_bold_font);
		owner->SetFont(&bold);
		BStringItem::DrawItem(owner, textFrame, complete);
		owner->SetFont(be_plain_font);
	} else {
		BStringItem::DrawItem(owner, textFrame, complete);
	}

	// Trailing edge, right to left: the waiting dot first, then the unread
	// count inside it. The leading edge belongs to the avatar.
	float trailing = frame.right - gui::ScalePx(6);

	// "Waiting on you" dot — drawn after the text so it is never painted
	// over, and in the same amber the tab badge uses so the two read as
	// one signal.
	if (fWaiting) {
		static const rgb_color kAttention = { 255, 176, 0, 255 };
		const float d   = gui::ScalePx(8);
		const float top = frame.top + (frame.Height() - d) / 2.0f;
		const BRect dot(trailing - d, top, trailing, top + d);
		owner->PushState();
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->SetHighColor(kAttention);
		owner->FillEllipse(dot);
		owner->PopState();
		trailing -= d + gui::ScalePx(4);
	}

	// Unread count. A number rather than a second dot: "how many" is the
	// question a bold row raises, and the feed can answer it exactly.
	if (fUnread > 0) {
		const std::string count = std::to_string(fUnread);
		owner->PushState();
		BFont bold(be_bold_font);
		bold.SetSize(bold.Size() - 1.0f);
		owner->SetFont(&bold);
		font_height fh;
		bold.GetHeight(&fh);
		const float w = owner->StringWidth(count.c_str());
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->SetHighColor(IsSelected()
			? ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR)
			: kColorUserLabel);
		owner->DrawString(count.c_str(),
			BPoint(trailing - w,
			       frame.top + (frame.Height() + fh.ascent - fh.descent) / 2.0f));
		owner->PopState();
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
	TreeGroupItem(role.title.empty() ? role.name : role.title, level, expanded),
	fRole(role.name)
{
	fHasColor = avatar::ParseColor(role.color, fColor);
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

// Repaint only the rows whose waiting state actually changed. No selection
// side effects, deliberately: see the header.
void
ProjectTreeView::SetWaitingSessions(const std::set<std::string>& waitingPaths)
{
	for (int32 i = 0; i < FullListCountItems(); ++i) {
		SessionTreeItem* item = dynamic_cast<SessionTreeItem*>(FullListItemAt(i));
		if (item == nullptr) continue;
		const bool waiting = waitingPaths.count(item->Path()) > 0;
		if (waiting == item->IsWaiting()) continue;
		item->SetWaiting(waiting);
		const int32 visible = IndexOf(item);
		if (visible >= 0) InvalidateItem(visible);   // -1 = in a collapsed branch
	}
}


// Repaint only the rows whose unread count actually changed. Keyed by
// person rather than by session path: unread is a property of who sent
// the message, and the board records names, not paths.
void
ProjectTreeView::SetUnreadByPerson(const std::map<std::string, int>& unread)
{
	for (int32 i = 0; i < FullListCountItems(); ++i) {
		SessionTreeItem* item = dynamic_cast<SessionTreeItem*>(FullListItemAt(i));
		if (item == nullptr || item->Person().empty()) continue;
		const auto found = unread.find(item->Person());
		const int n = (found == unread.end()) ? 0 : found->second;
		if (n == item->Unread()) continue;
		item->SetUnread(n);
		const int32 visible = IndexOf(item);
		if (visible >= 0) InvalidateItem(visible);   // -1 = in a collapsed branch
	}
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
	const bool secondary = (buttons & B_SECONDARY_MOUSE_BUTTON) != 0;

	auto popup = [&](BPopUpMenu* menu) {
		menu->SetTargetForItems(fTarget);
		BPoint screen = where;
		ConvertToScreen(&screen);
		menu->Go(screen, true, true, true);
	};
	auto withRole = [](uint32 what, const std::string& role) {
		BMessage* m = new BMessage(what);
		m->AddString("role", role.c_str());
		return m;
	};

	// A view row — the board, the activity feed — opens on a single
	// click. There is nothing else it could mean, and the window treats a
	// second open as "bring it forward", so this is safe to fire eagerly.
	if (ViewTreeItem* view = dynamic_cast<ViewTreeItem*>(item)) {
		if (!secondary && (buttons & B_PRIMARY_MOUSE_BUTTON))
			BMessenger(fTarget).SendMessage(view->Command());
		return;
	}

	// A role heading: double-click adds a person, right-click offers that
	// plus editing the role itself, single-click toggles like any heading.
	if (RoleTreeItem* role = dynamic_cast<RoleTreeItem*>(item)) {
		const std::string& name = role->RoleName();
		if (secondary) {
			BPopUpMenu* menu = new BPopUpMenu("rolectx", false, false);
			menu->AddItem(new BMenuItem("New person",
				withRole(gui::MSG_NEW_ROLE_SESSION, name)));
			menu->AddSeparatorItem();
			menu->AddItem(new BMenuItem("Edit role\xE2\x80\xA6",
				withRole(gui::MSG_ROLE_EDIT, name)));
			menu->AddItem(new BMenuItem("Delete role\xE2\x80\xA6",
				withRole(gui::MSG_ROLE_DELETE, name)));
			popup(menu);
			return;
		}
		if (clicks >= 2) {
			BMessage msg(gui::MSG_NEW_ROLE_SESSION);
			msg.AddString("role", name.c_str());
			BMessenger(fTarget).SendMessage(&msg);
			return;
		}
		if (buttons & B_PRIMARY_MOUSE_BUTTON) {
			if (item->IsExpanded()) Collapse(item);
			else                    Expand(item);
		}
		return;
	}

	// Any other heading toggles its branch wherever it is clicked, not
	// only on the latch. It is never selected. The Team heading also
	// offers "New role…" on right-click — the only way to create one.
	if (TreeGroupItem* group = dynamic_cast<TreeGroupItem*>(item)) {
		if (secondary && std::string(group->Text()) == "Team") {
			BPopUpMenu* menu = new BPopUpMenu("teamctx", false, false);
			menu->AddItem(new BMenuItem("New role\xE2\x80\xA6",
				new BMessage(gui::MSG_ROLE_NEW)));
			popup(menu);
			return;
		}
		if (buttons & B_PRIMARY_MOUSE_BUTTON) {
			if (item->IsExpanded()) Collapse(item);
			else                    Expand(item);
		}
		return;
	}

	if (SessionTreeItem* session = dynamic_cast<SessionTreeItem*>(item)) {
		if (secondary) {
			// Right-clicking a row outside the current selection makes it
			// the sole selection (Tracker-like), so the menu acts on what
			// was hit.
			if (!IsItemSelected(index)) Select(index);

			const bool person = !session->Person().empty();
			BPopUpMenu* menu = new BPopUpMenu("ctx", false, false);
			menu->AddItem(new BMenuItem("Open",
				new BMessage(gui::MSG_SESSION_SELECT)));
			if (person) {
				BMessage* assign = new BMessage(gui::MSG_TASK_NEW);
				assign->AddString("person", session->Person().c_str());
				menu->AddItem(new BMenuItem("Assign task\xE2\x80\xA6", assign));
				menu->AddSeparatorItem();
				menu->AddItem(new BMenuItem("Rename person\xE2\x80\xA6",
					new BMessage(gui::MSG_PERSON_RENAME)));
				menu->AddItem(new BMenuItem("Choose picture\xE2\x80\xA6",
					new BMessage(gui::MSG_PERSON_PICTURE)));
				menu->AddItem(new BMenuItem("Use initials",
					new BMessage(gui::MSG_PERSON_CLEAR_PICTURE)));
			}
			menu->AddItem(new BMenuItem(
				person ? "Rename conversation\xE2\x80\xA6" : "Rename\xE2\x80\xA6",
				new BMessage(gui::MSG_SESSION_RENAME)));
			menu->AddSeparatorItem();
			menu->AddItem(new BMenuItem("Delete",
				new BMessage(gui::MSG_SESSION_DELETE)));
			popup(menu);
			return;
		}
	}

	BOutlineListView::MouseDown(where);
}

ViewTreeItem::ViewTreeItem(const std::string& label, uint32 level,
                           uint32 command, Glyph glyph)
	:
	BStringItem(label.c_str(), level, false),
	fCommand(command),
	fGlyph(glyph)
{
}


void
ViewTreeItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
{
	// Background painted unconditionally, ignoring IsSelected(): keyboard
	// navigation can land on this row, but it must never look like a
	// selection the conversation commands would act on.
	const rgb_color bg = ui_color(B_LIST_BACKGROUND_COLOR);
	owner->SetHighColor(bg);
	owner->SetLowColor(bg);
	owner->FillRect(frame);

	// Glyph in the same slot, and at the same inset, that a person's
	// avatar takes in SessionTreeItem: the views sit one indent level in,
	// like the people do, so both columns of faces line up.
	float textLeft = frame.left + 4.0f;
	if (fGlyph != kNoGlyph) {
		const float side = frame.Height() - 2.0f;
		const BRect icon(frame.left + 2.0f, frame.top + 1.0f,
		                 frame.left + 2.0f + side, frame.top + 1.0f + side);
		if (fGlyph == kBoardGlyph)        glyph::DrawBoard(owner, icon);
		else if (fGlyph == kReportsGlyph) glyph::DrawReports(owner, icon);
		else                              glyph::DrawActivity(owner, icon);
		owner->SetDrawingMode(B_OP_COPY);
		textLeft = icon.right + 4.0f;
	}

	owner->SetHighColor(ui_color(B_LIST_ITEM_TEXT_COLOR));
	owner->MovePenTo(textLeft, BaselineIn(frame, *be_plain_font));
	owner->DrawString(Text());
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

	auto addSession = [&](const session::SessionInfo& s, uint32 level,
	                      const rgb_color* color) {
		SessionTreeItem* item = new SessionTreeItem(s, level, color);
		item->SetOpen(fOpen.count(s.path) > 0);
		AddItem(item);
	};
	auto heading = [&](const std::string& label, uint32 level) {
		AddItem(new TreeGroupItem(label, level, collapsed.count(label) == 0));
	};

	heading(fProjectName.empty() ? "No project" : fProjectName, kLevelRoot);

	// Team: one heading per role, its people beneath, newest first
	// (fSessions arrives sorted). A role with nobody in it still appears
	// — that is how you add the first person.
	heading("Team", kLevelBranch);
	std::set<std::string> knownRoles;
	for (const RoleInfo& role : fRoles) {
		knownRoles.insert(role.name);
		rgb_color color;
		const bool hasColor = avatar::ParseColor(role.color, color);
		const std::string label = role.title.empty() ? role.name : role.title;
		AddItem(new RoleTreeItem(role, kLevelRole, collapsed.count(label) == 0));
		for (const session::SessionInfo& s : fSessions)
			if (s.role == role.name)
				addSession(s, kLevelRoleSession, hasColor ? &color : nullptr);
	}

	// The project's own views, below the team and under a heading of
	// their own. The board and the feed belong to the project rather than
	// to any one person, so they are not filed among the people; but the
	// team is what the sidebar is mostly for, so it keeps the top of the
	// list and the views sit under it as a small, fixed pair. A sibling
	// of Team, so collapsing the root hides it too, and collapsible in
	// its own right once the team grows long.
	heading("Views", kLevelBranch);
	AddItem(new ViewTreeItem("Board", kLevelView, gui::MSG_SHOW_BOARD,
	                         ViewTreeItem::kBoardGlyph));
	AddItem(new ViewTreeItem("Activity", kLevelView, gui::MSG_SHOW_ACTIVITY,
	                         ViewTreeItem::kActivityGlyph));
	AddItem(new ViewTreeItem("Reports", kLevelView, gui::MSG_SHOW_REPORTS,
	                         ViewTreeItem::kReportsGlyph));

	// Unassigned: no role, or a role whose definition is gone. Shown only
	// when it has something in it.
	//
	// Every conversation belongs to a role now, so this branch is empty
	// in normal use and was a permanent empty heading. It is not deleted
	// outright because it is the only place an orphan can appear — delete
	// or rename a role and its conversations land here, and the sidebar
	// is the only way to reach a session, so dropping the branch
	// unconditionally would make them unreachable rather than merely
	// unfiled. Bucketed by date, since this pile is anonymous where a
	// role's people are few and named.
	const bool anyLoose = std::any_of(fSessions.begin(), fSessions.end(),
		[&knownRoles](const session::SessionInfo& s) {
			return s.role.empty() || knownRoles.count(s.role) == 0;
		});
	if (!anyLoose) return;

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
		addSession(s, kLevelLooseSession, nullptr);
	}
}
