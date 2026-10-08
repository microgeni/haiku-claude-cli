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
// How much of a message a bubble shows before deferring to the detail
// pane. Six lines holds a typical handoff; past that it is a document.
const size_t kBubbleLines = 6;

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


} // namespace


// ── FeedList ───────────────────────────────────────────────────────────
// The feed's BListView, existing for one override: geometry work must
// run when the LIST's frame is final, and only its own FrameResized
// knows that moment. See ActivityView::ListGeometryChanged.

class FeedList : public BListView {
public:
	explicit FeedList(ActivityView* owner)
		:
		BListView("feed", B_SINGLE_SELECTION_LIST),
		fOwner(owner)
	{
	}

	void FrameResized(float width, float height) override
	{
		BListView::FrameResized(width, height);
		if (fOwner != nullptr) fOwner->ListGeometryChanged();
	}

	// Every scroll funnels through here — the wheel, the bar, a drag,
	// and our own _ScrollToLatest — so this is the one place the view
	// can keep "is the reader at the tail?" truthful. BView's
	// ScrollTo(float, float) is a non-virtual convenience that calls
	// this overload.
	void ScrollTo(BPoint where) override
	{
		BListView::ScrollTo(where);
		if (fOwner != nullptr) fOwner->ScrollPositionChanged();
	}

private:
	ActivityView* fOwner;
};


// ── EventItem ──────────────────────────────────────────────────────────
EventItem::EventItem(const activity_ui::FeedEvent& event,
                     const board_ui::Person* sender, BBitmap* face)
	:
	BListItem(),
	fEvent(event),
	fFace(face),
	fMine(event.from.empty())
{
	if (sender != nullptr && sender->hasColor) fColor = sender->color;
}


// Wrap the body to `maxWidth`, at most kBubbleLines lines, the last one
// ellipsised when more follows — the full text is one click away in the
// detail pane, so the bubble is a reading surface, not an archive.
void
EventItem::_WrapBody(const BFont* font, float maxWidth)
{
	fLines.clear();
	fTextWidth = 0.0f;

	std::istringstream in(fEvent.body);
	std::string line;
	bool inCode = false;
	bool truncated = false;
	while (std::getline(in, line) && fLines.size() < kBubbleLines) {
		if (line.rfind("```", 0) == 0) { inCode = !inCode; continue; }
		if (inCode) continue;              // code belongs to the pane
		while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			line.pop_back();
		if (line.empty()) {
			if (!fLines.empty() && !fLines.back().empty())
				fLines.push_back("");
			continue;
		}
		// Greedy word wrap.
		std::istringstream words(line);
		std::string word, current;
		while (words >> word) {
			const std::string tryLine =
				current.empty() ? word : current + " " + word;
			if (font->StringWidth(tryLine.c_str()) <= maxWidth
			    || current.empty()) {
				current = tryLine;
				continue;
			}
			fLines.push_back(current);
			current = word;
			if (fLines.size() >= kBubbleLines) { truncated = true; break; }
		}
		if (!truncated && !current.empty()) fLines.push_back(current);
	}
	if (in.peek() != EOF || truncated) {
		while (fLines.size() > kBubbleLines) fLines.pop_back();
		if (!fLines.empty()) fLines.back() += " \xE2\x80\xA6";   // …
	}
	while (!fLines.empty() && fLines.back().empty()) fLines.pop_back();
	if (fLines.empty()) fLines.push_back("(empty message)");

	for (const std::string& l : fLines)
		fTextWidth = std::max(fTextWidth, font->StringWidth(l.c_str()));
}


void
EventItem::Update(BView* owner, const BFont* font)
{
	BListItem::Update(owner, font);

	const float pad    = gui::ScalePx(kRowPad);
	const float face   = gui::ScalePx(kFaceSize);
	const float gutter = gui::ScalePx(11.0f);
	// Bubble text may use at most the row minus face, gutter and the
	// breathing room a chat keeps on the far side of a bubble.
	const float avail = owner->Bounds().Width() - gutter - face - pad * 6.0f;
	_WrapBody(font, std::max(avail, gui::ScalePx(80.0f)));

	font_height fh;
	font->GetHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	// Header line + body lines, inside the bubble's padding, plus the
	// row's own margin; never shorter than the face.
	const float bubble = line * (1 + fLines.size()) + pad * 2.0f;
	SetHeight(std::max(bubble, face) + pad * 2.0f);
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
	const float gutter = gui::ScalePx(11.0f);
	const bool unread = !fEvent.read;

	// Unread marker in the left margin, as before: the gutter is the one
	// column that never moves, whichever side the bubble sits on.
	if (unread) {
		const float dot = gui::ScalePx(6.0f);
		BRect mark(frame.left + gui::ScalePx(2.0f),
		           frame.top + (frame.Height() - dot) / 2.0f,
		           frame.left + gui::ScalePx(2.0f) + dot,
		           frame.top + (frame.Height() + dot) / 2.0f);
		owner->SetHighColor(kColorUserLabel);
		owner->FillEllipse(mark);
	}

	// Header text: sender, a dim "→ recipient" (direction still matters —
	// a handoff has an addressee, unlike idle chatter), and the time.
	const std::string sender = NameOr(fEvent.from, "you");
	const std::string when   = WhenText(fEvent.when);

	// The bubble hugs its text, Telegram-fashion: as wide as the longest
	// line (or the header), no wider than the room. The user's own
	// messages sit on the RIGHT with no face — the one convention every
	// chat client shares, and what makes the feed read as a conversation
	// you are in rather than a log you are auditing.
	BFont headerFont(unread ? be_bold_font : be_plain_font);
	const std::string headerLeft = sender + "  \xE2\x86\x92 "
	                             + NameOr(fEvent.to, "anyone");
	float headerW = headerFont.StringWidth(headerLeft.c_str()) + pad
	              + owner->StringWidth(when.c_str());
	const float textW   = std::max(fTextWidth, headerW);
	const float bubbleH = line * (1 + fLines.size()) + pad * 2.0f;
	const float bubbleW = textW + pad * 2.0f;

	BRect bubble;
	BRect faceRect;
	if (fMine) {
		bubble.Set(frame.right - pad - bubbleW, frame.top + pad,
		           frame.right - pad, frame.top + pad + bubbleH);
	} else {
		faceRect.Set(frame.left + gutter, frame.top + pad,
		             frame.left + gutter + face, frame.top + pad + face);
		if (fFace != nullptr) {
			owner->SetDrawingMode(B_OP_ALPHA);
			owner->DrawBitmap(fFace, fFace->Bounds(), faceRect,
			                  B_FILTER_BITMAP_BILINEAR);
			owner->SetDrawingMode(B_OP_COPY);
		} else {
			avatar::DrawInitials(owner, faceRect, sender, fColor);
			owner->SetDrawingMode(B_OP_COPY);
		}
		bubble.Set(faceRect.right + pad, frame.top + pad,
		           faceRect.right + pad + bubbleW, frame.top + pad + bubbleH);
	}

	// The bubble: the sender's role colour for others, the user-label
	// blue for the user's own — both at a wash, so the text keeps its
	// contrast and the colour only says WHO, the way a group chat tints
	// names. Replies are not tinted differently: in a chat, an answer
	// looks like any other message.
	rgb_color fill = fMine ? kColorUserLabel : fColor;
	fill.alpha = 36;
	owner->PushState();
	owner->SetDrawingMode(B_OP_ALPHA);
	owner->SetHighColor(fill);
	owner->FillRoundRect(bubble, gui::ScalePx(7), gui::ScalePx(7));
	owner->PopState();

	const rgb_color textColor = selected
		? ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR)
		: ui_color(B_LIST_ITEM_TEXT_COLOR);

	// Header inside the bubble: bold sender while unread (the chat-client
	// convention), dim recipient, time at the bubble's far corner.
	float y = bubble.top + pad + fh.ascent;
	owner->SetFont(&headerFont);
	owner->SetHighColor(textColor);
	owner->DrawString(sender.c_str(), BPoint(bubble.left + pad, y));
	float x = bubble.left + pad + headerFont.StringWidth(sender.c_str());
	owner->SetFont(be_plain_font);
	rgb_color dim = textColor;
	dim.alpha = 140;
	owner->PushState();
	owner->SetDrawingMode(B_OP_ALPHA);
	owner->SetHighColor(dim);
	owner->DrawString(("  \xE2\x86\x92 " + NameOr(fEvent.to, "anyone")).c_str(),
	                  BPoint(x, y));
	if (!when.empty())
		owner->DrawString(when.c_str(),
			BPoint(bubble.right - pad - owner->StringWidth(when.c_str()), y));
	owner->PopState();

	// The body, read-state carried by opacity as before.
	rgb_color body = textColor;
	body.alpha = unread ? 255 : 170;
	owner->PushState();
	owner->SetDrawingMode(B_OP_ALPHA);
	owner->SetHighColor(body);
	for (const std::string& l : fLines) {
		y += line;
		owner->DrawString(l.c_str(), BPoint(bubble.left + pad, y));
	}
	owner->PopState();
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

	fList = new FeedList(this);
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

	// The list and its buttons travel together as one pane, so the
	// splitter below still divides "the feed" from "the message".
	// "Mark all as read" sits at the leading edge of the same row the
	// jump button parks in: the two are both "deal with what is below
	// the fold", and a chat client keeps exactly this pair.
	fReadAllBtn = new BButton("feedreadall", "Mark all as read",
	                          new BMessage(gui::MSG_ACTIVITY_READ_ALL));
	fReadAllBtn->SetEnabled(false);   // enabled while anything is unread
	// "Clear old" ARCHIVES finished conversations (see MSG handler in
	// ChatWindow): the feed is the board, so this button must not be able
	// to delete history or touch live cards. It goes to the window, which
	// owns the project root and the confirm dialog.
	fClearOldBtn = new BButton("feedclearold",
	                           "Clear old" B_UTF8_ELLIPSIS,
	                           new BMessage(gui::MSG_ACTIVITY_CLEAR_OLD));
	BGroupView* listPane = new BGroupView(B_VERTICAL, 0.0f);
	BLayoutBuilder::Group<>(listPane)
		.Add(listScroll, 1.0f)
		.AddGroup(B_HORIZONTAL, 0.0f)
			.Add(fReadAllBtn, 0.0f)
			.Add(fClearOldBtn, 0.0f)
			// Glue rather than a weight: the jump button parks hard
			// right, under the scroll bar it belongs to.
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
	if (fReadAllBtn != nullptr) fReadAllBtn->SetTarget(this);
	if (fClearOldBtn != nullptr) fClearOldBtn->SetTarget(this);
	// The list has a size and a scroll range only now, so this is the
	// first point at which jumping to the newest row can actually work.
	_ScrollToLatest();
}


// Scroll so the last row sits at the bottom of the viewport — or, when
// everything fits, park at the top.
//
// Derived from the rows' REAL frames, never from the scroll bar's range:
// the range lags the truth around fills and layout passes, and trusting
// it is what used to scroll past the end of the feed. A reader opening
// the view then saw the blank space below the last message — a black
// pane with the entire conversation hiding above it — with no hint that
// scrolling up was the answer. ItemFrame is computed from the items'
// own heights, so the worst this can do is land exactly on the last
// message.
void
ActivityView::_ScrollToLatest()
{
	if (fList == nullptr || fList->CountItems() <= 0) return;
	const float height = fList->Bounds().Height();
	if (height <= 0.0f) return;   // not laid out yet; FrameResized retries
	const float bottom = fList->ItemFrame(fList->CountItems() - 1).bottom;
	const float over   = bottom - height;
	fList->ScrollTo(0.0f, std::max(over, 0.0f));
	fFollowTail = true;
	if (fJumpBtn != nullptr) fJumpBtn->SetEnabled(false);
}


// Re-wrap every bubble for the list's current width. Update() recomputes
// the wrap and the row height; the list re-derives its frames from item
// heights, so an invalidate after the pass is all it takes.
void
ActivityView::_RewrapRows()
{
	if (fList == nullptr) return;
	BFont font;
	fList->GetFont(&font);
	for (int32 i = 0; i < fList->CountItems(); ++i)
		if (BListItem* item = fList->ItemAt(i))
			item->Update(fList, &font);
	fList->Invalidate();
}


void
ActivityView::ListGeometryChanged()
{
	if (fList == nullptr) return;
	// Note tail-ness BEFORE re-wrapping moves everything, with the
	// have-not-measured state counting as "at the tail" — the first real
	// layout after a fill must settle on the newest message.
	const bool follow = fFollowTail || _IsNearBottom();
	const float listWidth = fList->Bounds().Width();
	if (listWidth > 0.0f && listWidth != fWrapWidth) {
		fWrapWidth = listWidth;
		_RewrapRows();
	}
	if (follow) _ScrollToLatest();
}


void
ActivityView::ScrollPositionChanged()
{
	fFollowTail = _IsNearBottom();
	if (fJumpBtn != nullptr)
		fJumpBtn->SetEnabled(!fFollowTail
		                     && fList != nullptr
		                     && fList->CountItems() > 0);
}


bool
ActivityView::_IsNearBottom() const
{
	if (fList == nullptr || fList->CountItems() <= 0) return true;
	// Geometry, not the scroll bar's range, for the same reason
	// _ScrollToLatest uses it: the range lags the truth around fills.
	// A list not yet laid out counts as "at the end" — the first layout
	// should settle on the newest message.
	const BRect bounds = fList->Bounds();
	if (bounds.Height() <= 0.0f) return true;
	const float bottom =
		fList->ItemFrame(fList->CountItems() - 1).bottom;
	// The same tolerance the transcript uses, so the two feel alike.
	return bottom - bounds.bottom < 24.0f;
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
	// The face cache keys off the OLD roster's pictures, so it goes with
	// it — and the rows borrowing those bitmaps go first. Every caller
	// follows SetRoster with SetTasks, which rebuilds them; clearing here
	// too just means a caller that forgets cannot leave a dangling face.
	if (fList != nullptr) {
		while (BListItem* old = fList->RemoveItem(int32(0)))
			delete old;
	}
	for (auto& [name, bitmap] : fFaceCache)
		delete bitmap;
	fFaceCache.clear();
}


ActivityView::~ActivityView()
{
	for (auto& [name, bitmap] : fFaceCache)
		delete bitmap;
}


// The person's face at feed size, decoded at most once per roster. A
// null in the map is a real answer ("no picture; draw initials"), so
// presence is the tried-marker, not the value.
BBitmap*
ActivityView::_FaceFor(const board_ui::Person* person)
{
	if (person == nullptr || person->sessionPath.empty()) return nullptr;
	const auto found = fFaceCache.find(person->name);
	if (found != fFaceCache.end()) return found->second;
	BBitmap* const face =
		avatar::LoadPicture(person->sessionPath, gui::ScalePx(kFaceSize));
	fFaceCache[person->name] = face;
	return face;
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
	// Bodies come from the cache when the card is unchanged — List()
	// fills every attribute, so `modified` is fresh and so are the read
	// flags — and from disk only for cards that actually moved.
	std::vector<activity_ui::FeedEvent> events;
	std::map<std::string, CachedBody> keep;
	for (const board::Task& listed : tasks) {
		board::Task task;
		const auto cached = fBodyCache.find(listed.path);
		if (cached != fBodyCache.end()
		    && cached->second.modified == listed.modified
		    && listed.modified != 0) {
			task         = listed;
			task.request = cached->second.request;
			task.result  = cached->second.result;
		} else {
			if (!board::Read(listed.path, task)) continue;
		}
		keep[task.path] = { task.modified, task.request, task.result };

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

	// Swap rather than merge, so a deleted card's body does not sit in
	// memory for the life of the window.
	fBodyCache.swap(keep);

	std::sort(events.begin(), events.end(),
		[](const activity_ui::FeedEvent& a, const activity_ui::FeedEvent& b) {
			return a.when < b.when;
		});

	int32 restore = -1;
	fUnread = 0;
	for (const activity_ui::FeedEvent& e : events) {
		const board_ui::Person* const sender = _PersonNamed(e.from);
		fList->AddItem(new EventItem(e, sender, _FaceFor(sender)));
		if (!e.read) ++fUnread;
		if (e.taskPath == selectedPath && e.isReply == selectedWasReply)
			restore = fList->CountItems() - 1;
	}
	_UpdateTitle();
	if (fReadAllBtn != nullptr) fReadAllBtn->SetEnabled(fUnread > 0);

	if (restore >= 0) {
		fList->Select(restore);
	} else {
		// Newest last, so the end of the list is where the news is. Follow
		// it on the first fill, and after that only when the reader was
		// already at the end — a refresh must not yank them away from an
		// older message they had scrolled back to.
		fFollowTail = !fPopulated || stick;
		if (fFollowTail) {
			_ScrollToLatest();
			// And again once the layout has caught up: on the first fill
			// the list has no height yet, so the call above did nothing
			// — FrameResized settles it when the size arrives, and the
			// deferred jump covers a fill whose layout was already live.
			BMessenger(this).SendMessage(gui::MSG_ACTIVITY_JUMP);
		} else if (fJumpBtn != nullptr) {
			fJumpBtn->SetEnabled(true);   // news below the fold
		}
		_ShowDetail(nullptr);
	}
	fPopulated = fList->CountItems() > 0;
}


// Every message read at once — the whole point of a busy morning. One
// pass over the rows already in the list: each unread one gets its
// attribute written and its row repainted, and the window hears once at
// the end rather than once per message.
void
ActivityView::_MarkAllRead()
{
	if (fList == nullptr || fUnread == 0) return;
	for (int32 i = 0; i < fList->CountItems(); ++i) {
		EventItem* const item = dynamic_cast<EventItem*>(fList->ItemAt(i));
		if (item == nullptr || item->Event().read) continue;
		board::SetRead(item->Event().taskPath, item->Event().isReply, true);
		item->MarkRead();
	}
	fUnread = 0;
	_UpdateTitle();
	if (fReadAllBtn != nullptr) fReadAllBtn->SetEnabled(false);
	fList->Invalidate();
	fTarget.SendMessage(gui::MSG_UNREAD_CHANGED);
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
		if (fReadAllBtn != nullptr) fReadAllBtn->SetEnabled(fUnread > 0);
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

		case gui::MSG_ACTIVITY_READ_ALL:
			_MarkAllRead();
			break;

		case gui::MSG_ACTIVITY_CLEAR_OLD:
			// The window owns the project root, the board mutations and
			// the confirm dialog; the view only raises its hand. Works
			// from the tab and the standalone window alike — fTarget is
			// the ChatWindow either way.
			fTarget.SendMessage(gui::MSG_ACTIVITY_CLEAR_OLD);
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
		case gui::MSG_ACTIVITY_READ_ALL:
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
