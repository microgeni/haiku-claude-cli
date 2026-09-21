#ifndef HAIKU_CLAUDE_CLI_BOARD_WINDOW_H
#define HAIKU_CLAUDE_CLI_BOARD_WINDOW_H

#include <set>
#include <string>
#include <vector>

#include <ListView.h>
#include <Messenger.h>
#include <TextView.h>
#include <Window.h>

#include "board.h"

class BButton;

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

// One card. Draws the title, the assignee, and whether a turn is in
// flight for it, since a running task must not look idle.
class TaskItem : public BListItem {
public:
	TaskItem(const board::Task& task, bool running);

	void DrawItem(BView* owner, BRect frame, bool complete) override;
	void Update(BView* owner, const BFont* font) override;

	const board::Task& Task() const { return fTask; }
	const std::string& Path() const { return fTask.path; }
	bool Running() const { return fRunning; }

private:
	board::Task fTask;
	bool        fRunning;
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

	// Replace the board's contents. Cheap enough to call whenever the
	// tasks change; `running` are the paths with a turn in flight.
	void SetTasks(const std::vector<board::Task>& tasks,
	              const std::set<std::string>& running);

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

	BMessenger  fTarget;          // the ChatWindow that owns the project
	ColumnView* fColumns[4] = { nullptr, nullptr, nullptr, nullptr };
	BTextView*  fDetail     = nullptr;
	BButton*    fRunButton  = nullptr;
};

} // namespace board_ui

#endif // HAIKU_CLAUDE_CLI_BOARD_WINDOW_H
