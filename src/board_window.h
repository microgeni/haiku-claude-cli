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
// A window rather than a tab, deliberately. In this GUI a tab IS a
// conversation — ChatWindow::_Session() resolves through the front tab and
// is read in ~55 places — so a tab holding something other than a
// conversation would turn every one of those into a null case. The saved
// session browser already set the precedent in 1.15.0 by moving out of the
// sidebar into a window of its own.
//
// The window owns no policy. Running a task, marking it done, reassigning
// and deleting are all things ChatWindow already does, so every action
// here is posted to it as the same message the tree sends — with the task
// path carried explicitly, since this window has its own selection.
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

	bool InitiateDrag(BPoint where, int32 index, bool wasSelected) override;
	void MessageReceived(BMessage* msg) override;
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

class BoardWindow : public BWindow {
public:
	BoardWindow(BRect frame, const BMessenger& target);
	~BoardWindow() override;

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

	// Name the project in the title, so two board windows are telling
	// apart at a glance.
	void SetProjectName(const std::string& name);

	void MessageReceived(BMessage* msg) override;

	// Hide rather than quit, so the window toggles back with its state
	// intact — the same behaviour as the session browser.
	bool QuitRequested() override;

private:
	// The card selected in whichever column has one, or null.
	const TaskItem* _Selected() const;
	void _ShowDetail(const TaskItem* item);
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
	std::vector<Person> fRoster;
	// Owned; non-null only while at least one card is running.
	BMessageRunner* fPulse = nullptr;
};

} // namespace board_ui

#endif // HAIKU_CLAUDE_CLI_BOARD_WINDOW_H
