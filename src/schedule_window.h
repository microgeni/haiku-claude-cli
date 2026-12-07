#ifndef HAIKU_CLAUDE_CLI_SCHEDULE_WINDOW_H
#define HAIKU_CLAUDE_CLI_SCHEDULE_WINDOW_H

#include <string>
#include <vector>

#include <Button.h>
#include <ListItem.h>
#include <ListView.h>
#include <Messenger.h>
#include <MenuField.h>
#include <PopUpMenu.h>
#include <TextControl.h>
#include <TextView.h>
#include <Window.h>

#include "schedule.h"

// The Scheduled Jobs view: what this project does on its own.
//
// The board shows work that is waiting for somebody; the feed shows
// handoffs as they happen; this shows the standing instructions — the
// jobs that will run again whether or not anyone is here. That makes it
// the one view whose contents act on the project without being asked, so
// it is a management surface rather than a reader: the user can see every
// job, change its clock, pause it, run it out of turn, or delete it.
//
// Being able to pause and delete from here is the point, not a
// convenience. The tech lead can create jobs through the Schedule tool,
// and anything an agent can set running by itself the user must be able
// to stop without editing a file by hand.
//
// Like the board it reads .claude/schedules rather than keeping a store
// of its own, so the files and their attributes stay the single truth.
namespace schedule_ui {

// One choice offered in the editor's "Runs as" menu.
//
// A role and a person are both valid assignees — team::Match resolves
// either — but they behave differently for recurring work, which is why
// the menu distinguishes them. A role matches EVERY holder, and the
// runner takes the first one that is free, so a role-assigned job fails
// over when someone is mid-turn and survives that person being renamed or
// retired. A person-assigned job does neither. Roles are therefore listed
// first and are the default; a person is still offered, because with two
// developers you sometimes want the one who has the context.
struct Assignee {
	// What is STORED on the job, and what team::Match is given: a bare
	// person's name, or a canonical role name ("tech-lead"). Never the
	// decorated label — "Anna Lindqvist (developer)" matches nothing.
	std::string value;
	std::string label;        // what the menu shows ("Tech lead")
	bool        isRole = false;
};

// One row: the job's title, then its clock, assignee and last outcome.
// A disabled job is drawn dimmed rather than hidden — a paused job the
// user cannot see is a job they will not remember to resume.
class JobItem : public BListItem {
public:
	explicit JobItem(const schedule::Job& job);

	void DrawItem(BView* owner, BRect frame, bool complete) override;
	void Update(BView* owner, const BFont* font) override;

	const schedule::Job& Job() const { return fJob; }

private:
	schedule::Job fJob;
};

// The editor for one job, used for both New and Edit. A separate window
// rather than an inline form: a prompt is a paragraph, and the list has
// to stay readable behind it.
class JobDialog : public BWindow {
public:
	// `job` is the job being edited; pass a default-constructed Job to
	// create a new one. `roster` is the list of assignees that actually
	// resolve, offered as a menu rather than typed: the one string a user
	// would naturally copy from a hint ("Anna Lindqvist (developer)")
	// matches nobody, and an unresolvable assignee gives a job that
	// retries every minute forever and shows only as "never run".
	JobDialog(BRect frame, const BMessenger& target,
	          const schedule::Job& job, bool creating,
	          const std::vector<Assignee>& roster);

	void MessageReceived(BMessage* msg) override;

private:
	void _Apply();

	BMessenger    fTarget;
	schedule::Job fJob;
	bool          fCreating = false;
	BTextControl* fTitle    = nullptr;
	BMenuField*   fPerson   = nullptr;
	BTextControl* fEvery    = nullptr;
	// The time of day, blank for an interval-only job. Only usable with a
	// whole-day interval — schedule.h Job::atMin.
	BTextControl* fAt       = nullptr;
	BTextControl* fQuietFrom = nullptr;
	BTextControl* fQuietTo   = nullptr;
	BTextView*    fPrompt   = nullptr;
};

// The content and behaviour. Split from the window the way ReportsView is
// from ReportsWindow, so the same view serves as a tab (the default, View ▸
// Scheduled Jobs) and as a standalone window (… in New Window) with no
// duplicated logic. It talks to the hosting ChatWindow only through the
// gui::MSG_SCHEDULE_* codes, so it does not care which it is.
class ScheduleView : public BView {
public:
	explicit ScheduleView(const BMessenger& target);

	void AttachedToWindow() override;

	// Replace the contents. The caller has already read the directory.
	void SetJobs(const std::vector<schedule::Job>& list);
	void SetProjectName(const std::string& name);
	// The assignees the editor offers. Roles first, then people.
	void SetRoster(const std::vector<Assignee>& roster);

	// "Scheduled Jobs: project (3)" — used as the window title.
	const std::string& Title() const { return fTitle; }
	// The label for a TAB: "Scheduled Jobs (3)", without the project name
	// — a tab is already inside that project's window. Title() keeps the
	// project for the standalone window.
	const std::string& TabLabel() const { return fTabLabel; }

	void MessageReceived(BMessage* msg) override;

private:
	JobItem*    _Selected() const;
	void        _ShowDetail(JobItem* item);
	void        _UpdateTitle();
	void        _UpdateButtons();
	void        _OpenEditor(bool creating);
	// Apply what the editor sent back, then tell the window to refresh.
	void        _ApplyEdit(const BMessage* msg);
	void        _Changed();

	BMessenger  fTarget;
	BListView*  fList    = nullptr;
	BTextView*  fDetail  = nullptr;
	BButton*    fNew     = nullptr;
	BButton*    fEdit    = nullptr;
	BButton*    fToggle  = nullptr;
	BButton*    fRunNow  = nullptr;
	BButton*    fDelete  = nullptr;
	std::string fProjectName;
	std::string fTitle;
	std::string fTabLabel;
	std::vector<Assignee> fRoster;
	// Kept so a refresh does not lose the selected row — the view is
	// rebuilt every time a job runs, which rewrites its last_run.
	std::string fSelectedPath;
};

// A window with nothing in it but a ScheduleView.
class ScheduleWindow : public BWindow {
public:
	ScheduleWindow(BRect frame, const BMessenger& target);

	void SetJobs(const std::vector<schedule::Job>& list);
	void SetProjectName(const std::string& name);
	void SetRoster(const std::vector<Assignee>& roster);

	// Hide rather than quit, like the board and the reports, so the
	// window toggles back with its selection intact. ChatWindow's
	// QuitRequested must Quit() it.
	bool QuitRequested() override;

private:
	BMessenger    fTarget;
	ScheduleView* fSchedule = nullptr;   // owned by the view hierarchy
};

} // namespace schedule_ui

#endif // HAIKU_CLAUDE_CLI_SCHEDULE_WINDOW_H
