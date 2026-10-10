#include "board_window.h"

#include <sstream>

#include <Bitmap.h>
#include <Button.h>
#include <GroupLayout.h>
#include <GroupLayoutBuilder.h>
#include <LayoutBuilder.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <StringView.h>

#include "avatar.h"
#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "md_renderer.h"

namespace board_ui {

namespace {

// The drag message a card sends. Private to this file: dropping a task
// anywhere else means nothing.
constexpr uint32_t kMsgDragTask = 'TKDG';   // string "path"

const board::Status kStatuses[4] = {
	board::Status::Todo, board::Status::Doing,
	board::Status::Done, board::Status::Blocked,
};

// Display names live in board::StatusLabel so the column headers and the
// sidebar tree cannot drift apart.
const char* ColumnLabel(board::Status s)
{
	return board::StatusLabel(s);
}

} // namespace


// ── TaskItem ───────────────────────────────────────────────────────────

// Geometry shared by Update() (which sizes the row) and DrawItem()
// (which fills it). They have to agree or the card is clipped.
namespace {

const float kCardMarginX = 3.0f;   // gap between card and column edge
const float kCardMarginY = 2.0f;   // gap between one card and the next
const float kCardPad     = 6.0f;   // card edge to its contents
const float kCardRadius  = 4.0f;
const float kFaceSize    = 20.0f;  // avatar side, unscaled

// A card only reads as a tile if the surface behind it is a different
// one, so the column is recessed and the card sits at (or above) the
// list's own colour. Derived from B_LIST_BACKGROUND_COLOR rather than
// named outright, so both follow the user's theme — including a dark
// one, where "raised" has to lighten rather than darken.
bool DarkTheme()
{
	const rgb_color bg = ui_color(B_LIST_BACKGROUND_COLOR);
	return (bg.red + bg.green + bg.blue) < 384;
}

rgb_color GutterColor()
{
	return tint_color(ui_color(B_LIST_BACKGROUND_COLOR),
	                  DarkTheme() ? 1.15f : 1.05f);
}

rgb_color CardColor()
{
	const rgb_color bg = ui_color(B_LIST_BACKGROUND_COLOR);
	return DarkTheme() ? tint_color(bg, 0.88f) : bg;
}

// The progress entry for `path`, or null when that task is not running.
const TaskProgress* ProgressFor(
	const std::map<std::string, TaskProgress>& running, const std::string& path)
{
	const auto it = running.find(path);
	return it == running.end() ? nullptr : &it->second;
}

} // namespace


TaskItem::TaskItem(const board::Task& task, const TaskProgress* progress,
                   const Person* assignee, const Person* from)
	:
	BListItem(),
	fTask(task),
	fRunning(progress != nullptr)
{
	if (progress != nullptr) fProgress = *progress;
	// "anyone" is a real state — a task posted to the board with nobody
	// named — and it gets a face too, so the row is not ragged.
	_LoadFace(fAssignee, assignee, task.assignee.empty() ? "?" : task.assignee,
	          gui::ScalePx(kFaceSize));
	// Only a delegated task has a sender; a task the user posted by hand
	// has none and shows one face.
	if (!task.from.empty())
		_LoadFace(fFrom, from, task.from, gui::ScalePx(kFaceSize));
}


TaskItem::~TaskItem()
{
	delete fAssignee.picture;
	delete fFrom.picture;
}


void
TaskItem::SetProgress(const TaskProgress* progress)
{
	fRunning  = progress != nullptr;
	fProgress = progress != nullptr ? *progress : TaskProgress();
}


void
TaskItem::_LoadFace(Face& face, const Person* person,
                    const std::string& fallbackName, float size)
{
	(void)size;
	// The roster is the team as it stands now, and a task outlives the
	// person it was assigned to. Falling back to the name off the task
	// keeps a card readable after its assignee has left the team.
	face.name = (person != nullptr) ? person->name : fallbackName;
	if (person == nullptr) return;
	if (person->hasColor) face.color = person->color;
	// No picture on a card: initials on a disc in the role colour, the same
	// as the tree and the tab strip. The picture is the identity bar's, the
	// one surface with room to show it properly. face.picture stays null and
	// _DrawFace falls through to the initials path.
}


void
TaskItem::_DrawFace(BView* owner, BRect rect, const Face& face)
{
	if (face.Empty()) return;
	if (face.picture != nullptr) {
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->DrawBitmap(face.picture, face.picture->Bounds(), rect,
		                  B_FILTER_BITMAP_BILINEAR);
		owner->SetDrawingMode(B_OP_COPY);
	} else {
		avatar::DrawInitials(owner, rect, face.name, face.color);
		owner->SetDrawingMode(B_OP_COPY);
	}
}


void
TaskItem::Update(BView* owner, const BFont* font)
{
	BListItem::Update(owner, font);
	// Two rows of content: the title, then the faces. The face is the
	// taller of the two, so it — not the font — sets the second row.
	font_height fh;
	font->GetHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	const float face = gui::ScalePx(kFaceSize);
	SetHeight(line + face + gui::ScalePx(kCardPad) * 2.0f
	          + gui::ScalePx(kCardMarginY) * 2.0f + gui::ScalePx(3.0f));
}


void
TaskItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
{
	// The row's full width is the gap between cards, so it is painted in
	// the column's gutter colour and the card is inset within it. Painting
	// the card edge-to-edge instead is what made the column read as a
	// list rather than a board.
	owner->SetHighColor(GutterColor());
	owner->SetLowColor(GutterColor());
	owner->FillRect(frame);

	BRect card = frame;
	card.InsetBy(gui::ScalePx(kCardMarginX), gui::ScalePx(kCardMarginY));

	const rgb_color listBg = ui_color(B_LIST_BACKGROUND_COLOR);
	const bool dark = DarkTheme();
	const rgb_color cardBg = IsSelected()
		? ui_color(B_LIST_SELECTED_BACKGROUND_COLOR)
		: CardColor();

	owner->SetHighColor(cardBg);
	owner->FillRoundRect(card, gui::ScalePx(kCardRadius),
	                     gui::ScalePx(kCardRadius));

	// Border: the selection is a ring rather than a fill swap, which is
	// what lets the card keep looking like a card when it is selected.
	owner->SetHighColor(IsSelected()
		? ui_color(B_CONTROL_HIGHLIGHT_COLOR)
		: tint_color(listBg, dark ? 0.70f : 0.92f));
	owner->SetPenSize(IsSelected() ? 2.0f : 1.0f);
	owner->StrokeRoundRect(card, gui::ScalePx(kCardRadius),
	                       gui::ScalePx(kCardRadius));
	owner->SetPenSize(1.0f);

	font_height fh;
	owner->GetFontHeight(&fh);
	const float pad  = gui::ScalePx(kCardPad);
	const float face = gui::ScalePx(kFaceSize);

	BRect content = card;
	content.InsetBy(pad, pad);

	// Title, truncated to the card rather than spilling over its edge.
	owner->SetHighColor(IsSelected()
		? ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR)
		: ui_color(B_LIST_ITEM_TEXT_COLOR));
	BString title(fTask.title.c_str());
	owner->TruncateString(&title, B_TRUNCATE_END, content.Width());
	owner->DrawString(title.String(),
		BPoint(content.left, content.top + fh.ascent));

	// Bottom row: faces to the right, running pill to the left.
	const float faceTop = content.bottom - face;
	float faceRight = content.right;

	BRect assigneeRect(faceRight - face, faceTop, faceRight, faceTop + face);
	_DrawFace(owner, assigneeRect, fAssignee);

	if (!fFrom.Empty()) {
		// Side by side, not overlapping: a pool face is drawn on a square
		// background while initials are a disc, so an overlap cut with a
		// round halo would fit one and clip the other. Order reads
		// "from → for", right-most being who holds it now. Smaller,
		// because the sender is the lesser of the two facts.
		const float small = face * 0.75f;
		const float right = assigneeRect.left - gui::ScalePx(3.0f);
		BRect fromRect(right - small, faceTop + (face - small),
		               right, faceTop + face);
		_DrawFace(owner, fromRect, fFrom);
		faceRight = fromRect.left;
	} else {
		faceRight = assigneeRect.left;
	}

	// "running" has to be visible or a task in flight reads as idle and
	// invites a second Run. The elapsed time and tool count come with it:
	// "running…" alone is indistinguishable from stuck, however long the
	// turn takes.
	if (fRunning) {
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->SetHighColor(kColorUserLabel);
		BString pill("\xE2\x96\xB6 running");
		if (fProgress.started != 0) {
			const int secs = static_cast<int>(
				(system_time() - fProgress.started) / 1000000LL);
			char elapsed[24];
			if (secs < 60)
				std::snprintf(elapsed, sizeof(elapsed), "  %ds", secs);
			else
				std::snprintf(elapsed, sizeof(elapsed), "  %dm %ds",
				              secs / 60, secs % 60);
			pill << elapsed;
		}
		if (fProgress.tools > 0) {
			pill << "  \xC2\xB7 " << fProgress.tools
			     << (fProgress.tools == 1 ? " tool" : " tools");
		} else {
			pill << "\xE2\x80\xA6";
		}
		const float room = faceRight - content.left - gui::ScalePx(6.0f);
		owner->TruncateString(&pill, B_TRUNCATE_END, room);
		if (room > gui::ScalePx(20.0f)) {
			owner->DrawString(pill.String(),
				BPoint(content.left,
				       faceTop + (face + fh.ascent - fh.descent) / 2.0f));
		}
		owner->SetDrawingMode(B_OP_COPY);
	}
}


// ── ColumnView ─────────────────────────────────────────────────────────

ColumnView::ColumnView(const char* name, board::Status status,
                       BMessenger target)
	:
	BListView(name, B_SINGLE_SELECTION_LIST),
	fStatus(status),
	fTarget(target)
{
	// The empty space below the last card is part of the gutter: left at
	// the list's own colour it would read as one big blank card.
	SetViewColor(GutterColor());
	SetLowColor(GutterColor());
}


bool
ColumnView::InitiateDrag(BPoint where, int32 index, bool /*wasSelected*/)
{
	TaskItem* item = dynamic_cast<TaskItem*>(ItemAt(index));
	if (item == nullptr) return false;

	BMessage drag(kMsgDragTask);
	drag.AddString("path", item->Path().c_str());

	// Drag the card's own rectangle so the pointer carries something
	// recognisable rather than an outline of nothing.
	BRect frame = ItemFrame(index);
	DragMessage(&drag, frame, this);
	(void)where;
	return true;
}


void
ColumnView::MessageReceived(BMessage* msg)
{
	if (msg->what == kMsgDragTask) {
		const char* path = nullptr;
		if (msg->FindString("path", &path) == B_OK && path != nullptr) {
			// Moving a card to the column it already sits in is a no-op,
			// not a write: rewriting the attribute would touch the file
			// and set the node monitor off for nothing.
			if (_Holds(path)) return;

			BMessage move(gui::MSG_TASK_SET_STATUS);
			move.AddString("path", path);
			move.AddInt32("status", static_cast<int32>(fStatus));
			fTarget.SendMessage(&move);
		}
		return;
	}
	BListView::MessageReceived(msg);
}


void
ColumnView::MouseDown(BPoint where)
{
	uint32 buttons = 0;
	if (Window() != nullptr) {
		if (BMessage* msg = Window()->CurrentMessage())
			msg->FindInt32("buttons", reinterpret_cast<int32*>(&buttons));
	}

	// Only the secondary button is intercepted. Everything else must
	// reach the base class — BListView starts the drag from inside its
	// own MouseDown tracking loop, so swallowing a primary click here
	// would stop cards being dragged between columns.
	if ((buttons & B_SECONDARY_MOUSE_BUTTON) == 0) {
		BListView::MouseDown(where);
		return;
	}

	const int32 index = IndexOf(where);
	TaskItem* item =
		dynamic_cast<TaskItem*>((index >= 0) ? ItemAt(index) : nullptr);
	if (item == nullptr) return;

	// Right-clicking a card makes it the selection, so the menu acts on
	// what was hit — the rule the tree used, and Tracker's.
	Select(index);

	// The items are unparameterised: they go to the BoardWindow, which
	// attaches the selected card's path in _PostForSelection. One place
	// decides what "the selection" means.
	//
	// A task with a turn in flight is refused by ChatWindow for all
	// three of these, so the menu says so rather than offering an action
	// that would quietly do nothing.
	BPopUpMenu* menu = new BPopUpMenu("taskctx", false, false);
	const board::Status status = item->Task().status;
	const bool running = item->Running();
	if (status != board::Status::Done) {
		BMenuItem* run = new BMenuItem("Run", new BMessage(gui::MSG_TASK_RUN));
		run->SetEnabled(!running);
		menu->AddItem(run);
		// The one action a RUNNING card offers: stop the turn. The card
		// returns to To do, re-runnable — "pause" is honest about what
		// an interrupted turn can be: restarted, not resumed mid-thought.
		// A Doing card nobody is running (Assign's) is parked the same
		// way.
		if (running || status == board::Status::Doing) {
			menu->AddItem(new BMenuItem(
				running ? "Pause â stop and return to To do"
				        : "Pause â return to To do",
				new BMessage(gui::MSG_TASK_PAUSE)));
		}
		BMenuItem* done = new BMenuItem("Mark done",
			new BMessage(gui::MSG_TASK_DONE));
		done->SetEnabled(!running);
		menu->AddItem(done);
	} else {
		menu->AddItem(new BMenuItem("Reopen",
			new BMessage(gui::MSG_TASK_REOPEN)));
	}
	menu->AddSeparatorItem();
	BMenuItem* remove = new BMenuItem("Delete",
		new BMessage(gui::MSG_TASK_DELETE));
	remove->SetEnabled(!running);
	menu->AddItem(remove);
	menu->SetTargetForItems(fTarget);

	BPoint screen = where;
	ConvertToScreen(&screen);
	// Asynchronous, so Go() returns before the user chooses; the menu
	// must therefore delete itself rather than leak on every right-click.
	menu->SetAsyncAutoDestruct(true);
	menu->Go(screen, true, true, true);
}


// Whether this column already shows the given task.
bool
ColumnView::_Holds(const char* path) const
{
	for (int32 i = 0; i < CountItems(); ++i) {
		const TaskItem* item = dynamic_cast<TaskItem*>(ItemAt(i));
		if (item != nullptr && item->Path() == path) return true;
	}
	return false;
}


// ── BoardWindow ────────────────────────────────────────────────────────

BoardView::BoardView(const BMessenger& target)
	:
	BView("board", B_WILL_DRAW | B_FRAME_EVENTS),
	fTarget(target)
{
	// Without this the view draws as whatever was in the card view's
	// buffer when it is hosted in a tab rather than a window.
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	BGroupLayout* columns = new BGroupLayout(B_HORIZONTAL, gui::ScalePx(4));

	BView* columnStrip = new BView("columns", 0);
	columnStrip->SetLayout(columns);
	columnStrip->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	for (int i = 0; i < 4; ++i) {
		// The messenger and the invoker target are both left unset here
		// and wired up in AttachedToWindow(): neither can point at a view
		// that does not belong to a looper yet.
		fColumns[i] = new ColumnView(ColumnLabel(kStatuses[i]),
		                             kStatuses[i], BMessenger());
		// Carry the column's own index rather than relying on the
		// "source" pointer BInvoker adds: BListView inherits BView and
		// BInvoker both, so that pointer is the BInvoker subobject and
		// never compares equal to the ColumnView* we hold here.
		BMessage* selected = new BMessage(gui::MSG_BOARD_SELECT);
		selected->AddInt32("column", i);
		fColumns[i]->SetSelectionMessage(selected);
		fColumns[i]->SetInvocationMessage(new BMessage(gui::MSG_TASK_RUN));

		BScrollView* scroll = new BScrollView(
			(std::string("scroll-") + ColumnLabel(kStatuses[i])).c_str(),
			fColumns[i], 0, false, true, B_FANCY_BORDER);

		// Keep a column usable rather than letting four of them share the
		// width down to slivers.
		scroll->SetExplicitMinSize(BSize(gui::ScalePx(120), gui::ScalePx(120)));

		// A BStringView reports its PREFERRED width as its maximum — 74px
		// for "To do" — and a vertical group is no wider than its most
		// constrained child. Left alone, each column is capped at the
		// width of its own label, the strip at the sum of the four, and
		// B_AUTO_UPDATE_SIZE_LIMITS hands that cap to the window: min and
		// max width come out equal and the board opens narrow and refuses
		// to resize at all.
		BStringView* header = new BStringView("hdr", ColumnLabel(kStatuses[i]));
		header->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
		header->SetAlignment(B_ALIGN_CENTER);
		fHeaders[i] = header;

		columns->AddView(BGroupLayoutBuilder(B_VERTICAL, gui::ScalePx(2))
			.Add(header)
			.Add(scroll)
			.TopView());
	}

	fDetail = new BTextView("detail");
	fDetail->MakeEditable(false);
	// Styled: the detail pane renders the task's request as markdown, and
	// a non-stylable view would silently drop every run's font and colour.
	fDetail->SetStylable(true);
	// MdRenderer emits kColorText, a light grey chosen for the chat
	// transcript's dark background. On a default BTextView that is grey on
	// white and all but unreadable, so the pane takes the transcript's
	// colours — which is also where the user has seen markdown before.
	fDetail->SetViewColor(kColorChatBg);
	fDetail->SetLowColor(kColorChatBg);
	fDetail->SetFontAndColor(be_plain_font, B_FONT_ALL, &kColorText);
	fDetail->SetWordWrap(true);
	fDetail->SetInsets(gui::ScalePx(6), gui::ScalePx(6),
	                   gui::ScalePx(6), gui::ScalePx(6));
	BScrollView* detailScroll = new BScrollView("detailscroll", fDetail,
		0, false, true, B_FANCY_BORDER);

	// A floor for the splitter: without one the divider can be dragged
	// far enough to leave the pane a border with no text in it, and the
	// only way back is to guess where the invisible divider went.
	detailScroll->SetExplicitMinSize(BSize(B_SIZE_UNSET, gui::ScalePx(60)));

	fRunButton = new BButton("run", "Run",
		new BMessage(gui::MSG_TASK_RUN));
	fDeleteButton = new BButton("delete", "Delete",
		new BMessage(gui::MSG_TASK_DELETE));

	// A split rather than a plain group: the 3:1 ratio is only a starting
	// point, and how much of the window a task's request deserves depends
	// on the task. The weights still set the initial division; dragging
	// the divider overrides it from there.
	BLayoutBuilder::Group<>(this, B_VERTICAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(6))
		.AddSplit(B_VERTICAL, gui::ScalePx(3))
			.Add(columnStrip, 3.0f)
			.Add(detailScroll, 1.0f)
		.End()
		.AddGroup(B_HORIZONTAL, gui::ScalePx(6))
			.AddGlue()
			.Add(fRunButton)
			.Add(fDeleteButton)
		.End()
	.End();

	_ShowDetail(nullptr);
}


// Everything that needs a BMessenger to this view, which is only legal once
// the view belongs to a looper.
void
BoardView::AttachedToWindow()
{
	BView::AttachedToWindow();

	const BMessenger self(this);
	for (int i = 0; i < 4; ++i) {
		if (fColumns[i] == nullptr) continue;
		fColumns[i]->SetOwner(self);
		fColumns[i]->SetTarget(this);
	}
	if (fRunButton != nullptr)    fRunButton->SetTarget(this);
	if (fDeleteButton != nullptr) fDeleteButton->SetTarget(this);
}


BoardView::~BoardView()
{
	delete fPulse;
}


void
BoardView::SetProjectName(const std::string& name)
{
	fProjectName = name;
}


void
BoardView::SetRoster(const std::vector<Person>& roster)
{
	fRoster = roster;
}


const Person*
BoardView::_PersonNamed(const std::string& name) const
{
	if (name.empty()) return nullptr;
	for (const Person& p : fRoster)
		if (p.name == name) return &p;
	return nullptr;
}


void
BoardView::SetTasks(const std::vector<board::Task>& tasks,
                      const std::map<std::string, TaskProgress>& running)
{
	// Remember what was selected so a refresh — which happens after every
	// run, and now whenever the board directory changes — does not throw
	// away the card the user is reading.
	std::string selected;
	if (const TaskItem* item = _Selected()) selected = item->Path();

	for (int i = 0; i < 4; ++i) {
		while (BListItem* old = fColumns[i]->RemoveItem(int32(0)))
			delete old;
	}

	bool restored = false;
	for (const board::Task& task : tasks) {
		int column = 0;
		for (int i = 0; i < 4; ++i)
			if (kStatuses[i] == task.status) column = i;

		TaskItem* item = new TaskItem(task, ProgressFor(running, task.path),
		                              _PersonNamed(task.assignee),
		                              _PersonNamed(task.from));
		fColumns[column]->AddItem(item);

		if (!selected.empty() && task.path == selected) {
			fColumns[column]->Select(fColumns[column]->CountItems() - 1);
			_ShowDetail(item);
			restored = true;
		}
	}

	// The selected card can be gone — deleted, or moved out of the
	// project. Clearing the detail matters more than it looks: it is what
	// disables Run, and a stale pane would leave the button pointing at a
	// task that no longer exists.
	if (!restored) _ShowDetail(nullptr);

	// Counts in the headers: a kanban column says how much is in it, and
	// it is the one number you read a board for. "(12)", the same
	// parenthesised spelling the sidebar's unread counts use — one count
	// style everywhere a number sits beside a name.
	for (int i = 0; i < 4; ++i) {
		if (fHeaders[i] == nullptr) continue;
		const int32 n = fColumns[i]->CountItems();
		std::string label = ColumnLabel(kStatuses[i]);
		if (n > 0)
			label += "  (" + std::to_string(static_cast<int>(n)) + ")";
		fHeaders[i]->SetText(label.c_str());
	}

	_UpdatePulse();
}


// Refresh the running cards' figures in place. Deliberately does not
// rebuild: a tool finishing changes no task's existence or column, and a
// rebuild would cost a board re-read and drop the user's selection several
// times a turn.
void
BoardView::SetProgress(const std::map<std::string, TaskProgress>& running)
{
	for (int i = 0; i < 4; ++i) {
		if (fColumns[i] == nullptr) continue;
		for (int32 j = 0; j < fColumns[i]->CountItems(); ++j) {
			TaskItem* item = dynamic_cast<TaskItem*>(fColumns[i]->ItemAt(j));
			if (item == nullptr) continue;
			const TaskProgress* progress = ProgressFor(running, item->Path());
			// Only a card that is or was running can have changed here;
			// repainting the rest would flicker the whole board.
			if (progress == nullptr && !item->Running()) continue;
			item->SetProgress(progress);
			fColumns[i]->InvalidateItem(j);
		}
	}
	_UpdatePulse();
}


// The elapsed counters advance on their own, so something has to repaint
// them. Once a second, and only while a card is actually running — an idle
// board must not be waking the CPU.
void
BoardView::_UpdatePulse()
{
	bool anyRunning = false;
	for (int i = 0; i < 4 && !anyRunning; ++i) {
		if (fColumns[i] == nullptr) continue;
		for (int32 j = 0; j < fColumns[i]->CountItems(); ++j) {
			const TaskItem* item =
				dynamic_cast<TaskItem*>(fColumns[i]->ItemAt(j));
			if (item != nullptr && item->Running()) { anyRunning = true; break; }
		}
	}

	if (anyRunning == (fPulse != nullptr)) return;   // already in the right state

	delete fPulse;
	fPulse = nullptr;
	if (anyRunning) {
		BMessage tick(gui::MSG_TICK);
		fPulse = new BMessageRunner(BMessenger(this), &tick, 1000000LL);
	}
}


const TaskItem*
BoardView::_Selected() const
{
	for (int i = 0; i < 4; ++i) {
		const int32 index = fColumns[i]->CurrentSelection();
		if (index < 0) continue;
		if (const TaskItem* item =
		        dynamic_cast<TaskItem*>(fColumns[i]->ItemAt(index)))
			return item;
	}
	return nullptr;
}


void
BoardView::_ShowDetail(const TaskItem* item)
{
	if (fDetail == nullptr) return;

	if (item == nullptr) {
		_RenderMarkdown("*Select a task to see its request and result.*");
		if (fRunButton) fRunButton->SetEnabled(false);
		return;
	}

	const board::Task& task = item->Task();

	// Read the body from disk: List() fills the attributes but not the
	// request or the Done note, and the detail pane is the one place
	// those actually matter.
	board::Task full;
	const bool ok = board::Read(task.path, full);

	const std::string title = full.title.empty() ? task.title : full.title;

	// H2, not H1: the pane is a few hundred pixels tall and a 1.6x golden
	// heading ate a visible share of it.
	std::string text = "## " + title;

	// The cards show faces rather than names, so this is where the names
	// are written out: a face you do not recognise has to be resolvable
	// somewhere, and the pane is one click away.
	std::string who = task.assignee.empty() ? "anyone" : task.assignee;
	if (!task.from.empty()) who += " \xE2\x86\x90 from " + task.from;
	text += "\n\n*For " + who + "*";

	if (ok && !full.request.empty()) {
		// board::TitleOf derives the title FROM the request's first line,
		// so that line is at risk of being said twice. Drop it from the
		// body only when the heading already shows it in full — when the
		// title is a shortened form, the complete line is still worth
		// reading, and cutting it would lose text the user typed.
		std::string first = full.request.substr(0, full.request.find('\n'));
		size_t hashes = 0;
		while (hashes < first.size() && first[hashes] == '#') ++hashes;
		if (hashes > 0 && hashes < first.size() && first[hashes] == ' ')
			first.erase(0, hashes + 1);
		while (!first.empty() && (first.back() == ' ' || first.back() == '\r'))
			first.pop_back();

		std::string body = full.request;
		if (first == title) {
			const size_t nl = full.request.find('\n');
			body = (nl == std::string::npos) ? std::string()
			                                 : full.request.substr(nl + 1);
		}
		if (body.find_first_not_of(" \t\r\n") != std::string::npos)
			text += "\n\n" + body;
	} else {
		text += "\n\n*(no request body)*";
	}

	if (ok && !full.result.empty())
		text += "\n\n---\n\n### Done note\n\n" + full.result;

	_RenderMarkdown(text);

	// A finished task has nothing to run, and a running one must not be
	// started twice.
	if (fRunButton) fRunButton->SetEnabled(task.status != board::Status::Done);
}


// Render markdown into the detail pane, replacing what was there.
//
// Fenced code blocks are the renderer's one blind spot: in a chat tab
// ChatWindow strips them before MdRenderer ever sees them, so they are
// unwrapped here and emitted as monospace runs. Without this a task
// whose request contains code would show its ``` fences literally.
void
BoardView::_RenderMarkdown(const std::string& text)
{
	fDetail->SetText("");

	md::MdRenderer renderer(fDetail);
	// A detail pane is read from the top; the renderer's habit of
	// scrolling to the end belongs to a streaming transcript, not here.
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
BoardView::_PostForSelection(uint32 what)
{
	const TaskItem* item = _Selected();
	if (item == nullptr) return;

	// Double-clicking a card invokes Run, which bypasses the Run button
	// and so its disabled state too. A finished task has nothing left to
	// run, so refuse it here as well.
	if (what == gui::MSG_TASK_RUN
	    && item->Task().status == board::Status::Done) {
		return;
	}

	BMessage msg(what);
	msg.AddString("path", item->Path().c_str());
	fTarget.SendMessage(&msg);
}


void
BoardView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		// The once-a-second pulse that advances the elapsed counter on a
		// running card. Repaints only the running ones; a board with
		// nothing in flight has no runner at all.
		case gui::MSG_TICK: {
			for (int i = 0; i < 4; ++i) {
				if (fColumns[i] == nullptr) continue;
				for (int32 j = 0; j < fColumns[i]->CountItems(); ++j) {
					const TaskItem* item =
						dynamic_cast<TaskItem*>(fColumns[i]->ItemAt(j));
					if (item != nullptr && item->Running())
						fColumns[i]->InvalidateItem(j);
				}
			}
			break;
		}

		case gui::MSG_SHOW_BOARD:
			// Handed straight back to ChatWindow rather than hiding
			// ourselves: it owns the toggle, and it is also what raises
			// the chat window afterwards. Doing half of it here would
			// leave the two windows disagreeing about which is in front.
			fTarget.SendMessage(gui::MSG_SHOW_BOARD);
			break;

		case gui::MSG_BOARD_SELECT: {
			// Selecting in one column clears the others, so "the
			// selection" stays a single card across the whole board.
			//
			// Clearing a column makes it send this message too, and that
			// echo must not bounce back and clear the card the user just
			// picked. Only a column that still HAS a selection clears the
			// others; an echo arrives with none and falls through to the
			// detail refresh.
			int32 column = -1;
			msg->FindInt32("column", &column);
			if (column >= 0 && column < 4
			    && fColumns[column]->CurrentSelection() >= 0) {
				for (int i = 0; i < 4; ++i) {
					if (i != column && fColumns[i]->CurrentSelection() >= 0)
						fColumns[i]->DeselectAll();
				}
			}
			_ShowDetail(_Selected());
			break;
		}

		case gui::MSG_TASK_RUN:
		case gui::MSG_TASK_DONE:
		case gui::MSG_TASK_REOPEN:
		case gui::MSG_TASK_DELETE:
		case gui::MSG_TASK_PAUSE:
			_PostForSelection(msg->what);
			break;

		case gui::MSG_TASK_SET_STATUS:
			// Forward a drop straight through; the window that owns the
			// project does the write and refreshes everyone.
			fTarget.SendMessage(msg);
			break;

		default:
			BView::MessageReceived(msg);
			break;
	}
}


// ---------------------------------------------------------------------------
// BoardWindow — a shell around one BoardView.
// ---------------------------------------------------------------------------

BoardWindow::BoardWindow(BRect frame, const BMessenger& target)
	:
	BWindow(frame, "Board", B_DOCUMENT_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	        B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fTarget(target)
{
	fBoard = new BoardView(target);
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fBoard)
	.End();

	// The board's own copy of the shortcut that opens it. A menu shortcut
	// only fires in the window owning the menu, and the View menu belongs
	// to ChatWindow — so without this the combination is one-way: it
	// brings the board up and then cannot send it back.
	AddShortcut('B', B_COMMAND_KEY | B_SHIFT_KEY,
	            new BMessage(gui::MSG_SHOW_BOARD));
}


void
BoardWindow::SetTasks(const std::vector<board::Task>& tasks,
                      const std::map<std::string, TaskProgress>& running)
{
	if (fBoard != nullptr) fBoard->SetTasks(tasks, running);
}


void
BoardWindow::SetProgress(const std::map<std::string, TaskProgress>& running)
{
	if (fBoard != nullptr) fBoard->SetProgress(running);
}


void
BoardWindow::SetRoster(const std::vector<Person>& roster)
{
	if (fBoard != nullptr) fBoard->SetRoster(roster);
}


void
BoardWindow::SetProjectName(const std::string& name)
{
	if (fBoard != nullptr) fBoard->SetProjectName(name);
	// Name the project in the title, so two board windows are told apart
	// at a glance.
	SetTitle(name.empty() ? "Board" : ("Board: " + name).c_str());
}


// Anything this shell does not handle belongs to the view inside it. The
// board's own messages arrive addressed to the view once it is attached,
// but callers that hold only the window (and the shortcut above) still
// post here.
void
BoardWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_TICK:
		case gui::MSG_SHOW_BOARD:
		case gui::MSG_BOARD_SELECT:
		case gui::MSG_TASK_RUN:
		case gui::MSG_TASK_DONE:
		case gui::MSG_TASK_REOPEN:
		case gui::MSG_TASK_DELETE:
		case gui::MSG_TASK_PAUSE:
		case gui::MSG_TASK_SET_STATUS:
			if (fBoard != nullptr) {
				fBoard->MessageReceived(msg);
				return;
			}
			break;
		default:
			break;
	}
	BWindow::MessageReceived(msg);
}


bool
BoardWindow::QuitRequested()
{
	// Hide, do not close: the board toggles off the View menu and should
	// come back showing what it showed before.
	if (!IsHidden()) Hide();
	// Escape dismisses the board, so hand focus back deliberately rather
	// than leaving it to whichever window happens to be underneath.
	fTarget.SendMessage(gui::MSG_RAISE_CHAT);
	return false;
}

} // namespace board_ui
