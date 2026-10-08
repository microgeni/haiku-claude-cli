#include "activity_window.h"

#include <algorithm>
#include <ctime>
#include <sstream>

#include <Bitmap.h>
#include <Button.h>
#include <ControlLook.h>
#include <GroupView.h>
#include <ScrollBar.h>
#include <LayoutBuilder.h>
#include <ScrollView.h>
#include <StringView.h>

#include "avatar.h"
#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "md_renderer.h"

namespace activity_ui {

namespace {

const float kRowPad   = 5.0f;
const float kFaceSize = 24.0f;

// "you" rather than "" — a task the user posted by hand carries no
// sender, and a blank name in a feed reads as a bug.
std::string NameOr(const std::string& name, const char* fallback)
{
	return name.empty() ? fallback : name;
}

// Time as a reader wants it: a clock for today, a date before that.
// Nobody scanning today's work wants to read the date on every line.
std::string WhenText(time_t when)
{
	if (when == 0) return "";
	char buf[64];
	const time_t now = std::time(nullptr);
	struct tm whenTm {};
	struct tm nowTm {};
	localtime_r(&when, &whenTm);
	localtime_r(&now, &nowTm);
	const bool today = whenTm.tm_year == nowTm.tm_year
	                && whenTm.tm_yday == nowTm.tm_yday;
	std::strftime(buf, sizeof(buf), today ? "%H:%M" : "%d %b %H:%M", &whenTm);
	return buf;
}

// The first non-empty line of the body, for the row's preview.
std::string FirstLine(const std::string& text)
{
	std::istringstream in(text);
	std::string line;
	while (std::getline(in, line)) {
		const size_t at = line.find_first_not_of(" \t\r");
		if (at == std::string::npos) continue;
		if (line.rfind("```", 0) == 0) continue;
		return line.substr(at);
	}
	return "";
}

} // namespace


// ── EventItem ──────────────────────────────────────────────────────────

EventItem::EventItem(const activity_ui::FeedEvent& event,
                     const board_ui::Person* sender)
	:
	BListItem(),
	fEvent(event)
{
	if (sender == nullptr) return;
	if (sender->hasColor) fColor = sender->color;
	if (!sender->sessionPath.empty())
		fFace = avatar::LoadPicture(sender->sessionPath, gui::ScalePx(kFaceSize));
}


EventItem::~EventItem()
{
	delete fFace;
}


void
EventItem::Update(BView* owner, const BFont* font)
{
	BListItem::Update(owner, font);
	// Two text lines — the "who and when" header, then the preview — but
	// the face is taller than both, so it sets the floor.
	font_height fh;
	font->GetHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	SetHeight(std::max(line * 2.0f, gui::ScalePx(kFaceSize))
	          + gui::ScalePx(kRowPad) * 2.0f);
}


void
EventItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
{
	const bool selected = IsSelected();
	const rgb_color bg = selected
		? ui_color(B_LIST_SELECTED_BACKGROUND_COLOR)
		: ui_color(B_LIST_BACKGROUND_COLOR);
	owner->SetHighColor(bg);
	owner->SetLowColor(bg);
	owner->FillRect(frame);

	font_height fh;
	owner->GetFontHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	const float pad  = gui::ScalePx(kRowPad);
	const float face = gui::ScalePx(kFaceSize);

	// The sender's face on the left, so the eye can follow one column
	// down the feed to find a person. Inset past the unread gutter.
	const float gutter = gui::ScalePx(11.0f);
	BRect faceRect(frame.left + gutter, frame.top + pad,
	               frame.left + gutter + face, frame.top + pad + face);
	if (fFace != nullptr) {
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->DrawBitmap(fFace, fFace->Bounds(), faceRect,
		                  B_FILTER_BITMAP_BILINEAR);
		owner->SetDrawingMode(B_OP_COPY);
	} else {
		avatar::DrawInitials(owner, faceRect, NameOr(fEvent.from, "you"),
		                     fColor);
		owner->SetDrawingMode(B_OP_COPY);
	}

	const float textLeft = faceRect.right + pad * 1.5f;
	const rgb_color textColor = selected
		? ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR)
		: ui_color(B_LIST_ITEM_TEXT_COLOR);
	const bool unread = !fEvent.read;

	// An unread marker in the left margin, the way a mail or chat client
	// does it. Weight alone is hard to judge on a single row with nothing
	// beside it to compare against; a dot is unambiguous.
	if (unread) {
		const float dot = gui::ScalePx(6.0f);
		BRect mark(frame.left + gui::ScalePx(2.0f),
		           frame.top + (frame.Height() - dot) / 2.0f,
		           frame.left + gui::ScalePx(2.0f) + dot,
		           frame.top + (frame.Height() + dot) / 2.0f);
		owner->SetHighColor(kColorUserLabel);
		owner->FillEllipse(mark);
	}

	// Header: who → who, then the time hard right.
	const std::string when = WhenText(fEvent.when);
	float timeWidth = 0.0f;
	if (!when.empty()) {
		timeWidth = owner->StringWidth(when.c_str()) + pad;
		rgb_color dim = textColor;
		dim.alpha = 150;
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->SetHighColor(dim);
		owner->DrawString(when.c_str(),
			BPoint(frame.right - timeWidth, frame.top + pad + fh.ascent));
		owner->SetDrawingMode(B_OP_COPY);
	}

	// An arrow, not the word "to": the direction is the whole point of
	// the line and it has to survive being read at a glance. Bold while
	// unread, plain once read — the chat-client convention.
	const std::string who = NameOr(fEvent.from, "you")
		+ " \xE2\x86\x92 " + NameOr(fEvent.to, "anyone");
	BFont headerFont(unread ? be_bold_font : be_plain_font);
	owner->SetFont(&headerFont);
	owner->SetHighColor(textColor);
	BString header(who.c_str());
	owner->TruncateString(&header, B_TRUNCATE_END,
		frame.right - textLeft - timeWidth - pad);
	owner->DrawString(header.String(),
		BPoint(textLeft, frame.top + pad + fh.ascent));
	owner->SetFont(be_plain_font);

	// Preview: the reply's first line, or the request's. The task title
	// is not repeated — for a request it IS the first line.
	std::string preview = FirstLine(fEvent.body);
	if (fEvent.isReply && !fEvent.title.empty())
		preview = fEvent.title + ": " + preview;
	rgb_color previewColor = fEvent.isReply ? kColorModelLabel : textColor;
	// Opacity carries read state on the second line, where bold would
	// make the row shout. The reply tint stays either way, so a reply
	// still reads as a reply.
	previewColor.alpha = unread ? 255 : 150;
	owner->SetDrawingMode(B_OP_ALPHA);
	owner->SetHighColor(previewColor);
	BString previewStr(preview.c_str());
	owner->TruncateString(&previewStr, B_TRUNCATE_END,
		frame.right - textLeft - pad);
	owner->DrawString(previewStr.String(),
		BPoint(textLeft, frame.top + pad + line + fh.ascent));
	owner->SetDrawingMode(B_OP_COPY);
}


// ── ActivityWindow ─────────────────────────────────────────────────────

ActivityView::ActivityView(const BMessenger& target)
	:
	BView("activity", B_WILL_DRAW | B_FRAME_EVENTS),
	fTarget(target)
{
	// Otherwise the view draws whatever was in the card view's buffer
	// when it is hosted in a tab rather than a window.
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	fList = new BListView("feed", B_SINGLE_SELECTION_LIST);
	fList->SetSelectionMessage(new BMessage(gui::MSG_ACTIVITY_SELECT));
	// Target deferred to AttachedToWindow(): a BMessenger to a view needs
	// a looper, which this view does not have yet.
	BScrollView* listScroll = new BScrollView("feedscroll", fList,
		0, false, true, B_FANCY_BORDER);
	listScroll->SetExplicitMinSize(BSize(gui::ScalePx(220), gui::ScalePx(120)));

	// The same jump-to-newest button the transcript has, in the same
	// place relative to its scroll area and sized to the scroll bar so the
	// two line up. Disabled unless there is something below the fold: on a
	// fixed-height row a disabled button costs nothing and keeps the row
	// from changing shape.
	fJumpBtn = new BButton("feedjump", "\xE2\x86\x93", // ↓
	                       new BMessage(gui::MSG_ACTIVITY_JUMP));
	fJumpBtn->SetToolTip("Scroll down to the newest message");
	fJumpBtn->SetEnabled(false);
	{
		float sbW = B_V_SCROLL_BAR_WIDTH;
		if (be_control_look != nullptr) {
			const float w = be_control_look->GetScrollBarWidth(B_VERTICAL);
			if (w > 0.0f) sbW = w;
		}
		const float rowH = gui::ScalePx(18.0f);
		fJumpBtn->SetExplicitSize(BSize(sbW + 1.0f, rowH));
	}

	// The list and its button travel together as one pane, so the splitter
	// below still divides "the feed" from "the message".
	BGroupView* listPane = new BGroupView(B_VERTICAL, 0.0f);
	BLayoutBuilder::Group<>(listPane)
		.Add(listScroll, 1.0f)
		.AddGroup(B_HORIZONTAL, 0.0f)
			// Glue rather than a weight: the button parks hard right,
			// under the scroll bar it belongs to.
			.AddGlue()
			.Add(fJumpBtn, 0.0f)
		.End()
	.End();

	fDetail = new BTextView("detail");
	fDetail->MakeEditable(false);
	fDetail->SetStylable(true);
	fDetail->SetViewColor(kColorChatBg);
	fDetail->SetLowColor(kColorChatBg);
	fDetail->SetFontAndColor(be_plain_font, B_FONT_ALL, &kColorText);
	fDetail->SetWordWrap(true);
	fDetail->SetInsets(gui::ScalePx(6), gui::ScalePx(6),
	                   gui::ScalePx(6), gui::ScalePx(6));
	BScrollView* detailScroll = new BScrollView("detailscroll", fDetail,
		0, false, true, B_FANCY_BORDER);
	detailScroll->SetExplicitMinSize(BSize(B_SIZE_UNSET, gui::ScalePx(80)));

	// Split, like the board: how much room the message body deserves
	// depends on the message.
	BLayoutBuilder::Group<>(this, B_VERTICAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(6))
		.AddSplit(B_VERTICAL, gui::ScalePx(3))
			.Add(listPane, 2.0f)
			.Add(detailScroll, 1.0f)
		.End()
	.End();

	// Same one-key round trip as the board.
	_ShowDetail(nullptr);
	_UpdateTitle();
}


void
ActivityView::AttachedToWindow()
{
	BView::AttachedToWindow();
	if (fList != nullptr)    fList->SetTarget(this);
	if (fJumpBtn != nullptr) fJumpBtn->SetTarget(this);
	// The list has a size and a scroll range only now, so this is the
	// first point at which jumping to the newest row can actually work.
	_ScrollToLatest();
}


// Scroll so the last row sits at the bottom of the viewport.
//
// Driven from the scroll bar's range rather than from ItemFrame() and
// Bounds(): before the first layout pass the list has no height, so the
// arithmetic yields a negative offset and the feed stays parked at the
// top — which is exactly what it used to do.
void
ActivityView::_ScrollToLatest()
{
	if (fList == nullptr || fList->CountItems() <= 0) return;
	BScrollBar* const sb = fList->ScrollBar(B_VERTICAL);
	if (sb != nullptr) {
		float min = 0.0f, max = 0.0f;
		sb->GetRange(&min, &max);
		if (max > min) sb->SetValue(max);
	} else {
		const BRect last = fList->ItemFrame(fList->CountItems() - 1);
		const float over = last.bottom - fList->Bounds().Height();
		if (over > 0.0f) fList->ScrollTo(0.0f, over);
	}
	if (fJumpBtn != nullptr) fJumpBtn->SetEnabled(false);
}


bool
ActivityView::_IsNearBottom() const
{
	if (fList == nullptr) return true;
	const BScrollBar* const sb = fList->ScrollBar(B_VERTICAL);
	if (sb == nullptr) return true;
	float min = 0.0f, max = 0.0f;
	sb->GetRange(&min, &max);
	// The same tolerance the transcript uses, so the two feel alike.
	return (max - sb->Value()) < 24.0f;
}


void
ActivityView::SetProjectName(const std::string& name)
{
	fProjectName = name;
	_UpdateTitle();
}


void
ActivityView::_UpdateTitle()
{
	std::string title = fProjectName.empty() ? "Activity"
	                                         : "Activity: " + fProjectName;
	const std::string count = fUnread > 0
		? "  (" + std::to_string(fUnread) + ")" : std::string();
	fTitle    = title + count;
	fTabLabel = "Activity" + count;
}


void
ActivityView::SetRoster(const std::vector<board_ui::Person>& roster)
{
	fRoster = roster;
}


const board_ui::Person*
ActivityView::_PersonNamed(const std::string& name) const
{
	if (name.empty()) return nullptr;
	for (const board_ui::Person& p : fRoster)
		if (p.name == name) return &p;
	return nullptr;
}


void
ActivityView::SetTasks(const std::vector<board::Task>& tasks)
{
	if (fList == nullptr) return;

	// Whether the reader is at the end, measured BEFORE the rebuild —
	// afterwards the scroll range has changed and the answer is meaningless.
	const bool stick = _IsNearBottom();

	// Remember the selection across a refresh, which happens on every
	// board change — the same reason the board does it.
	std::string selectedPath;
	bool selectedWasReply = false;
	if (const EventItem* item =
	        dynamic_cast<EventItem*>(fList->ItemAt(fList->CurrentSelection()))) {
		selectedPath    = item->Event().taskPath;
		selectedWasReply = item->Event().isReply;
	}

	while (BListItem* old = fList->RemoveItem(int32(0)))
		delete old;

	// Flatten: every task is its request, plus its reply if it has one.
	std::vector<activity_ui::FeedEvent> events;
	for (const board::Task& listed : tasks) {
		// List() fills attributes but not bodies, so each task is read.
		// Boards are small — one directory of small files — and this only
		// runs when the board changes.
		board::Task task;
		if (!board::Read(listed.path, task)) continue;

		activity_ui::FeedEvent request;
		request.taskPath = task.path;
		request.from     = task.from;
		request.to       = task.assignee;
		request.title    = task.title;
		request.body     = task.request;
		request.when     = task.created;
		request.read     = task.readRequest;
		events.push_back(request);

		if (task.result.empty()) continue;
		activity_ui::FeedEvent reply;
		reply.taskPath = task.path;
		// The reply goes back the way the request came.
		reply.from     = task.assignee;
		reply.to       = task.from;
		reply.title    = task.title;
		reply.body     = task.result;
		// `completed` is write-once; `modified` is rewritten by status
		// changes, so it is only a fallback for tasks finished before
		// that attribute existed.
		reply.when     = task.completed ? task.completed : task.modified;
		reply.isReply  = true;
		reply.read     = task.readReply;
		events.push_back(reply);
	}

	std::sort(events.begin(), events.end(),
		[](const activity_ui::FeedEvent& a, const activity_ui::FeedEvent& b) {
			return a.when < b.when;
		});

	int32 restore = -1;
	fUnread = 0;
	for (const activity_ui::FeedEvent& e : events) {
		fList->AddItem(new EventItem(e, _PersonNamed(e.from)));
		if (!e.read) ++fUnread;
		if (e.taskPath == selectedPath && e.isReply == selectedWasReply)
			restore = fList->CountItems() - 1;
	}
	_UpdateTitle();

	if (restore >= 0) {
		fList->Select(restore);
	} else {
		// Newest last, so the end of the list is where the news is. Follow
		// it on the first fill, and after that only when the reader was
		// already at the end — a refresh must not yank them away from an
		// older message they had scrolled back to.
		if (!fPopulated || stick) {
			_ScrollToLatest();
			// And again once the layout has caught up. On the first fill
			// the list has no scroll range yet, so the call above is a
			// no-op; posting one to ourselves runs it after this message
			// is done and the range exists.
			BMessenger(this).SendMessage(gui::MSG_ACTIVITY_JUMP);
		} else if (fJumpBtn != nullptr) {
			fJumpBtn->SetEnabled(true);   // news below the fold
		}
		_ShowDetail(nullptr);
	}
	fPopulated = fList->CountItems() > 0;
}


void
ActivityView::_ShowDetail(EventItem* item)
{
	if (fDetail == nullptr) return;

	// Selecting a message IS reading it: the pane below shows the whole
	// body, so there is nothing further to do to have read it.
	if (item != nullptr && !item->Event().read) {
		board::SetRead(item->Event().taskPath, item->Event().isReply, true);
		item->MarkRead();
		if (fUnread > 0) --fUnread;
		_UpdateTitle();
		// Redraw this row alone. A full SetTasks would be correct and
		// wasteful: it re-reads every task from disk to repaint one line.
		fList->InvalidateItem(fList->IndexOf(item));
		// Tell the window explicitly, rather than leaving it to the node
		// monitor. Writing the attribute does fire a watch on the board
		// directory, but that is a 0.4s debounce away and only while the
		// watches are armed for this project — too indirect for feedback
		// the user is looking straight at. The sidebar row and the tab
		// for this person clear as soon as the row is clicked.
		fTarget.SendMessage(gui::MSG_UNREAD_CHANGED);
	}

	std::string text;
	if (item == nullptr) {
		text = "*Select a message to read it in full.*";
	} else {
		const activity_ui::FeedEvent& e = item->Event();
		text = "## " + NameOr(e.from, "you") + " \xE2\x86\x92 "
		     + NameOr(e.to, "anyone");
		const std::string when = WhenText(e.when);
		if (!when.empty() || !e.title.empty()) {
			text += "\n\n*" + (e.isReply ? std::string("Reply \xE2\x80\x94 ")
			                             : std::string("Task \xE2\x80\x94 "))
			     + e.title + (when.empty() ? "" : "  \xC2\xB7  " + when) + "*";
		}
		text += "\n\n" + e.body;
	}

	fDetail->SetText("");
	md::MdRenderer renderer(fDetail);
	renderer.SetAutoScroll(false);

	std::istringstream in(text);
	std::string line;
	bool inCode = false;
	while (std::getline(in, line)) {
		if (line.rfind("```", 0) == 0) {
			inCode = !inCode;
			continue;
		}
		if (inCode) {
			md::Run run;
			run.monospace = true;
			run.text      = line + "\n";
			renderer.AppendRun(run);
		} else {
			renderer.Write(line + "\n");
		}
	}
	renderer.Flush();
	fDetail->ScrollToOffset(0);
}


void
ActivityView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_SHOW_ACTIVITY:
			// ChatWindow owns the toggle, the same way it does the
			// board's: doing half of it here would leave the two
			// disagreeing about which window is in front.
			fTarget.SendMessage(gui::MSG_SHOW_ACTIVITY);
			break;

		case gui::MSG_ACTIVITY_JUMP:
			_ScrollToLatest();
			break;

		case gui::MSG_ACTIVITY_SELECT:
			_ShowDetail(dynamic_cast<EventItem*>(
				fList->ItemAt(fList->CurrentSelection())));
			break;

		default:
			BView::MessageReceived(msg);
			break;
	}
}


// ---------------------------------------------------------------------------
// ActivityWindow — a shell around one ActivityView.
// ---------------------------------------------------------------------------

ActivityWindow::ActivityWindow(BRect frame, const BMessenger& target)
	:
	BWindow(frame, "Activity", B_DOCUMENT_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	        B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fTarget(target)
{
	fFeed = new ActivityView(target);
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fFeed)
	.End();

	// Same one-key round trip as the board: a menu shortcut only fires in
	// the window owning the menu, so without this the combination could
	// open the feed and never send it back.
	AddShortcut('A', B_COMMAND_KEY | B_SHIFT_KEY,
	            new BMessage(gui::MSG_SHOW_ACTIVITY));
}


void
ActivityWindow::SetRoster(const std::vector<board_ui::Person>& roster)
{
	if (fFeed != nullptr) fFeed->SetRoster(roster);
}


void
ActivityWindow::SetTasks(const std::vector<board::Task>& tasks)
{
	if (fFeed == nullptr) return;
	fFeed->SetTasks(tasks);
	// The unread count lives in the title, and only the view knows it.
	SetTitle(fFeed->Title().c_str());
}


void
ActivityWindow::SetProjectName(const std::string& name)
{
	if (fFeed == nullptr) return;
	fFeed->SetProjectName(name);
	SetTitle(fFeed->Title().c_str());
}


void
ActivityWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_SHOW_ACTIVITY:
		case gui::MSG_ACTIVITY_SELECT:
			if (fFeed != nullptr) {
				fFeed->MessageReceived(msg);
				// Reading a message changes the unread count.
				SetTitle(fFeed->Title().c_str());
				return;
			}
			break;
		default:
			break;
	}
	BWindow::MessageReceived(msg);
}


bool
ActivityWindow::QuitRequested()
{
	if (!IsHidden()) Hide();
	fTarget.SendMessage(gui::MSG_RAISE_CHAT);
	return false;
}

} // namespace activity_ui
