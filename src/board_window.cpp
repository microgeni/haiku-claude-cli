#include "board_window.h"

#include <sstream>

#include <Button.h>
#include <GroupLayout.h>
#include <GroupLayoutBuilder.h>
#include <LayoutBuilder.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <StringView.h>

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

TaskItem::TaskItem(const board::Task& task, bool running)
	:
	BListItem(),
	fTask(task),
	fRunning(running)
{
}


void
TaskItem::Update(BView* owner, const BFont* font)
{
	BListItem::Update(owner, font);
	// Two lines: the title, then the assignee beneath it. A card that
	// only showed the title would hide the one thing you scan a board
	// for — who is it waiting on.
	font_height fh;
	font->GetHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	SetHeight(line * 2.0f + gui::ScalePx(10));
}


void
TaskItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
{
	const rgb_color bg = IsSelected()
		? ui_color(B_LIST_SELECTED_BACKGROUND_COLOR)
		: ui_color(B_LIST_BACKGROUND_COLOR);
	owner->SetHighColor(bg);
	owner->SetLowColor(bg);
	owner->FillRect(frame);

	font_height fh;
	owner->GetFontHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	const float pad  = gui::ScalePx(5);

	// Title, truncated to the column's width rather than spilling.
	owner->SetHighColor(ui_color(B_LIST_ITEM_TEXT_COLOR));
	BString title(fTask.title.c_str());
	owner->TruncateString(&title, B_TRUNCATE_END, frame.Width() - pad * 2.0f);
	owner->DrawString(title.String(),
		BPoint(frame.left + pad, frame.top + pad + fh.ascent));

	// Second line: who it is for, and whether it is running right now.
	// "running" has to be visible or a task in flight reads as idle and
	// invites a second Run.
	std::string sub = fTask.assignee.empty() ? "anyone" : fTask.assignee;
	if (!fTask.from.empty()) sub += "  \xE2\x86\x90 " + fTask.from;   // ←
	if (fRunning)            sub = "\xE2\x96\xB6 running \xE2\x80\xA6 " + sub;

	rgb_color subColor = ui_color(B_LIST_ITEM_TEXT_COLOR);
	subColor.alpha = 160;
	owner->SetHighColor(fRunning ? kColorUserLabel : subColor);
	owner->SetDrawingMode(B_OP_ALPHA);
	BString subStr(sub.c_str());
	owner->TruncateString(&subStr, B_TRUNCATE_END, frame.Width() - pad * 2.0f);
	owner->DrawString(subStr.String(),
		BPoint(frame.left + pad, frame.top + pad + line + fh.ascent));
	owner->SetDrawingMode(B_OP_COPY);
}


// ── ColumnView ─────────────────────────────────────────────────────────

ColumnView::ColumnView(const char* name, board::Status status,
                       BMessenger target)
	:
	BListView(name, B_SINGLE_SELECTION_LIST),
	fStatus(status),
	fTarget(target)
{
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

BoardWindow::BoardWindow(BRect frame, const BMessenger& target)
	:
	BWindow(frame, "Board", B_DOCUMENT_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	        B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fTarget(target)
{
	BGroupLayout* columns = new BGroupLayout(B_HORIZONTAL, gui::ScalePx(4));

	BView* columnStrip = new BView("columns", 0);
	columnStrip->SetLayout(columns);
	columnStrip->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	for (int i = 0; i < 4; ++i) {
		fColumns[i] = new ColumnView(ColumnLabel(kStatuses[i]),
		                             kStatuses[i], BMessenger(this));
		// Carry the column's own index rather than relying on the
		// "source" pointer BInvoker adds: BListView inherits BView and
		// BInvoker both, so that pointer is the BInvoker subobject and
		// never compares equal to the ColumnView* we hold here.
		BMessage* selected = new BMessage(gui::MSG_BOARD_SELECT);
		selected->AddInt32("column", i);
		fColumns[i]->SetSelectionMessage(selected);
		fColumns[i]->SetInvocationMessage(new BMessage(gui::MSG_TASK_RUN));
		fColumns[i]->SetTarget(this);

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

	fRunButton = new BButton("run", "Run",
		new BMessage(gui::MSG_TASK_RUN));
	BButton* deleteButton = new BButton("delete", "Delete",
		new BMessage(gui::MSG_TASK_DELETE));

	BLayoutBuilder::Group<>(this, B_VERTICAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(6))
		.Add(columnStrip, 3.0f)
		.Add(detailScroll, 1.0f)
		.AddGroup(B_HORIZONTAL, gui::ScalePx(6))
			.AddGlue()
			.Add(fRunButton)
			.Add(deleteButton)
		.End()
	.End();

	fRunButton->SetTarget(this);
	deleteButton->SetTarget(this);
	_ShowDetail(nullptr);
}


void
BoardWindow::SetProjectName(const std::string& name)
{
	SetTitle(name.empty() ? "Board" : ("Board: " + name).c_str());
}


void
BoardWindow::SetTasks(const std::vector<board::Task>& tasks,
                      const std::set<std::string>& running)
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

		TaskItem* item = new TaskItem(task, running.count(task.path) > 0);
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
}


const TaskItem*
BoardWindow::_Selected() const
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
BoardWindow::_ShowDetail(const TaskItem* item)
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

	std::string text;
	if (ok && !full.request.empty()) {
		// The title IS the request's first line (board::TitleOf), so
		// printing both would say the same thing twice. Promote that line
		// to a heading instead — unless the body already opens with one.
		text = (full.request[0] == '#') ? full.request : "# " + full.request;
	} else {
		text = "# " + task.title + "\n\n*(no request body)*";
	}

	if (ok && !full.result.empty())
		text += "\n\n---\n\n## Done note\n\n" + full.result;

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
BoardWindow::_RenderMarkdown(const std::string& text)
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
BoardWindow::_PostForSelection(uint32 what)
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
BoardWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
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
			_PostForSelection(msg->what);
			break;

		case gui::MSG_TASK_SET_STATUS:
			// Forward a drop straight through; the window that owns the
			// project does the write and refreshes everyone.
			fTarget.SendMessage(msg);
			break;

		default:
			BWindow::MessageReceived(msg);
			break;
	}
}


bool
BoardWindow::QuitRequested()
{
	// Hide, do not close: the board toggles off the View menu and should
	// come back showing what it showed before.
	if (!IsHidden()) Hide();
	return false;
}

} // namespace board_ui
