// project_tree.cpp — the docked project sidebar (see project_tree.h).

#include "project_tree.h"

#include <ctime>

#include <Font.h>
#include <InterfaceDefs.h>
#include <MenuItem.h>
#include <Message.h>
#include <PopUpMenu.h>
#include <Window.h>

#include "gui_messages.h"

namespace {

// Outline levels. The root is 0; a Files branch would sit at 1 beside
// Conversations, its folders at 2+, which is why sessions start at 3.
const uint32 kLevelRoot     = 0;
const uint32 kLevelBranch   = 1;
const uint32 kLevelBucket   = 2;
const uint32 kLevelSession  = 3;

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

SessionTreeItem::SessionTreeItem(const std::string& title,
                                 const std::string& path, int turns)
	:
	BStringItem("", kLevelSession, false),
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
// ProjectTreeView
// ---------------------------------------------------------------------------

ProjectTreeView::ProjectTreeView(BHandler* target)
	:
	BOutlineListView("projecttree", B_MULTIPLE_SELECTION_LIST),
	fTarget(target)
{
	// Double-click / Enter on a row is "open". The window's handler reads
	// the selection back through SelectedSession(), so a heading that
	// somehow gets invoked is harmless — it is simply not a session.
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
ProjectTreeView::SetSessions(const std::vector<session::SessionInfo>& sessions)
{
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
	if (Window() != nullptr) {
		if (BMessage* msg = Window()->CurrentMessage())
			msg->FindInt32("buttons", reinterpret_cast<int32*>(&buttons));
	}

	const int32 index = IndexOf(where);
	BListItem* item = (index >= 0) ? ItemAt(index) : nullptr;

	// A heading toggles its branch wherever it is clicked, not only on the
	// latch. It is never selected.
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

	auto heading = [&](const std::string& label, uint32 level) {
		TreeGroupItem* h = new TreeGroupItem(label, level,
			collapsed.count(label) == 0);
		AddItem(h);
		return h;
	};

	heading(fProjectName.empty() ? "No project" : fProjectName, kLevelRoot);
	heading("Conversations", kLevelBranch);

	// fSessions arrives newest-first, so emitting a bucket heading each
	// time the bucket changes yields Today → Yesterday → This week →
	// Earlier in order without a second pass.
	const time_t today = TodayStart();
	std::string bucket;
	for (const session::SessionInfo& s : fSessions) {
		const time_t when = s.modified ? s.modified : s.created;
		const std::string b = BucketFor(when, today);
		if (b != bucket) {
			bucket = b;
			heading(bucket, kLevelBucket);
		}
		SessionTreeItem* item = new SessionTreeItem(s.title, s.path, s.turns);
		item->SetOpen(fOpen.count(s.path) > 0);
		AddItem(item);
	}
}
