#ifndef HAIKU_CLAUDE_CLI_BOARD_WINDOW_H
#define HAIKU_CLAUDE_CLI_BOARD_WINDOW_H

#include <map>
#include <set>
#include <string>
#include <vector>

#include <GraphicsDefs.h>
#include <ListView.h>
#include <MessageRunner.h>
#include <Messenger.h>
#include <TextView.h>
#include <Window.h>

#include "board.h"

class BBitmap;
class BButton;
class BStringView;

// The board as a kanban: one column per status, tasks as cards, drag to
// move between columns.
//
// Split into a view and a window shell so the board can be hosted either
// way. BoardView holds all the content and behaviour; BoardWindow is a
// shell that puts one in a window of its own. ChatWindow puts another in a
// tab, which is the default — the board is usually the thing you want
// beside a conversation, and a tab is one keystroke away.
//
// This reverses an earlier decision recorded here, that the board had to be
// a window because "a tab IS a conversation" and a non-conversation tab
// would turn every ChatWindow::_Session() call into a null case. It does:
// ClaudeTabView::FrontTab() and TabAt() dynamic_cast to ChatTabView, so
// with the board in front _Session() IS null. The claim once made here,
// that every call site was already guarded, was false — Settings, Export,
// the Model menu and Remote Control dereferenced it unchecked, and opening
// Settings from the board tab crashed the app (2026-09-29). Any code that
// runs from a menu, a timer or an async reply must treat _Session() as
// nullable. A board tab makes the chat chrome inert, and only that.
//
// Neither form owns any policy. Running a task, marking it done,
// reassigning and deleting are all things ChatWindow already does, so every
// action here is posted to it as the same message the tree sends — with the
// task path carried explicitly, since the board has its own selection.
namespace board_ui {

// A team member the board can put a face to.
//
// Cards show faces rather than names — a name repeated on every card is
// a column of text to read, where a face is recognised at a glance. The
// board cannot look faces up itself: avatar::LoadPicture reads them from
// the session file, and the session store belongs to ChatWindow. So the
// roster it already builds for the tree is handed over with the tasks.
struct Person {
	std::string name;         // claude:person — matches Task::assignee/from
	std::string sessionPath;  // where the face is stored
	rgb_color   color    = { 128, 128, 128, 255 };  // role colour
	bool        hasColor = false;
};

// How far a running task has got. A card that says only "running…" tells
// you nothing for however long the turn takes, which is the whole reason
// orchestration feels stalled: the work is happening but the board cannot
// say so. Elapsed time and a tool count are the two facts the window
// already knows, and together they distinguish "thinking hard" from "hung".
struct TaskProgress {
	bigtime_t started = 0;   // system_time() when the run began
	int       tools   = 0;   // tool calls finished so far
};

// One card. Draws as a kanban card: a rounded tile with the title, a
// running pill, and the faces of who it is for and who it came from.
class TaskItem : public BListItem {
public:
	TaskItem(const board::Task& task, const TaskProgress* progress,
	         const Person* assignee, const Person* from);
	~TaskItem() override;

	void DrawItem(BView* owner, BRect frame, bool complete) override;
	void Update(BView* owner, const BFont* font) override;

	const board::Task& Task() const { return fTask; }
	const std::string& Path() const { return fTask.path; }
	bool Running() const { return fRunning; }

	// Update the live figures without rebuilding the card, so a tool
	// finishing does not cost a full board reload.
	void SetProgress(const TaskProgress* progress);

private:
	// A face to draw: the person's picture, or their initials on a disc
	// in the role colour when they have none.
	struct Face {
		BBitmap*    picture = nullptr;   // owned
		std::string name;
		rgb_color   color = { 128, 128, 128, 255 };

		bool Empty() const { return name.empty(); }
	};

	// Fill `face` from `person`, loading the picture at `size` px.
	static void _LoadFace(Face& face, const Person* person,
	                      const std::string& fallbackName, float size);
	static void _DrawFace(BView* owner, BRect rect, const Face& face);

	board::Task  fTask;
	bool         fRunning;
	TaskProgress fProgress;
	Face         fAssignee;
	Face         fFrom;
};

// One status column. A list that can start a drag and accept a drop.
class ColumnView : public BListView {
public:
	ColumnView(const char* name, board::Status status, BMessenger target);

	board::Status Status() const { return fStatus; }

	// Retarget the column after construction. A BMessenger to a BView is
	// only valid once that view is attached to a looper, so BoardView
	// cannot build one for itself in its constructor — it wires the
	// columns up from AttachedToWindow() instead. Named SetOwner rather
	// than SetTarget so it cannot be confused with BInvoker::SetTarget,
	// which BListView also has and which does something different.
	void SetOwner(const BMessenger& target) { fTarget = target; }

	bool InitiateDrag(BPoint where, int32 index, bool wasSelected) override;
	void MessageReceived(BMessage* msg) override;
	// Delete removes the selected card, the same action as the context
	// menu's Delete and the Delete button — so it confirms first and
	// refuses a card with a turn in flight. Every other key falls
	// through to BListView, which is what moves the selection.
	void KeyDown(const char* bytes, int32 numBytes) override;
	// Right-click opens the card menu; every other button falls through
	// to BListView, which is where the drag is started.
	void MouseDown(BPoint where) override;

private:
	// Whether this column already shows the given task, which makes a
	// drop onto it a no-op.
	bool _Holds(const char* path) const;

	board::Status fStatus;
	BMessenger    fTarget;
};

// The board's content and all of its behaviour. Hosted either by
// BoardWindow or directly as a tab in ChatWindow.
class BoardView : public BView {
public:
	explicit BoardView(const BMessenger& target);
	~BoardView() override;

	// Wire the columns and buttons to this view. Deferred from the
	// constructor because BMessenger(this) needs a looper (see SetOwner).
	void AttachedToWindow() override;

	// Replace the board's contents. Cheap enough to call whenever the
	// tasks change; `running` maps the path of each task with a turn in
	// flight to how far it has got.
	void SetTasks(const std::vector<board::Task>& tasks,
	              const std::map<std::string, TaskProgress>& running);

	// Update just the running cards' figures. Separate from SetTasks
	// because a tool finishing changes nothing about which tasks exist or
	// which column they are in: rebuilding for it would throw away the
	// selection and re-read the whole board several times a turn.
	void SetProgress(const std::map<std::string, TaskProgress>& running);

	// The people whose faces the cards draw. Set before SetTasks; the
	// cards are built from whatever roster is current at that moment.
	void SetRoster(const std::vector<Person>& roster);

	// Remember which project this board is showing. The view only stores
	// it; BoardWindow puts it in the title, and a tab puts it in its label.
	void SetProjectName(const std::string& name);
	const std::string& ProjectName() const { return fProjectName; }

	void MessageReceived(BMessage* msg) override;

private:
	// Every selected card, in column then list order. A column is a
	// multiple-selection list, and all of the board's actions apply to a
	// batch.
	std::vector<const TaskItem*> _SelectedItems() const;
	// Point the detail pane and the Run button at the current selection,
	// whatever its size. Replaces the old _ShowDetail(_Selected()) call
	// at every site, so one card and five are decided in one place.
	void _RefreshDetail();
	void _ShowDetail(const TaskItem* item);
	void _ShowMultiDetail(const std::vector<const TaskItem*>& items);
	void _RenderMarkdown(const std::string& text);
	void _PostForSelection(uint32 what);
	// The roster entry for `name`, or null if nobody by that name is on
	// the team any more.
	const Person* _PersonNamed(const std::string& name) const;
	// Start or stop the once-a-second repaint that advances the elapsed
	// counters. Runs only while something is actually running, so an idle
	// board costs nothing.
	void _UpdatePulse();

	BMessenger   fTarget;          // the ChatWindow that owns the project
	ColumnView*  fColumns[4] = { nullptr, nullptr, nullptr, nullptr };
	BStringView* fHeaders[4] = { nullptr, nullptr, nullptr, nullptr };
	BTextView*   fDetail     = nullptr;
	BButton*     fRunButton  = nullptr;
	BButton*     fDeleteButton = nullptr;   // kept only to retarget it
	std::string  fProjectName;
	std::vector<Person> fRoster;
	// Owned; non-null only while at least one card is running.
	BMessageRunner* fPulse = nullptr;
};

// A window with nothing in it but a BoardView. Kept so the board can still
// be opened beside the chat — on a second monitor, or simply to watch cards
// move while a turn runs in the tab the board would otherwise cover.
class BoardWindow : public BWindow {
public:
	BoardWindow(BRect frame, const BMessenger& target);

	// Forwarded to the inner view, so every existing caller is unaffected
	// by the split.
	void SetTasks(const std::vector<board::Task>& tasks,
	              const std::map<std::string, TaskProgress>& running);
	void SetProgress(const std::map<std::string, TaskProgress>& running);
	void SetRoster(const std::vector<Person>& roster);
	void SetProjectName(const std::string& name);

	void MessageReceived(BMessage* msg) override;

	// Hide rather than quit, so the window toggles back with its state
	// intact — the same behaviour as the session browser.
	bool QuitRequested() override;

private:
	BMessenger fTarget;
	BoardView* fBoard = nullptr;   // owned by the view hierarchy
};

} // namespace board_ui

#endif // HAIKU_CLAUDE_CLI_BOARD_WINDOW_H
