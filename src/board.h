#ifndef HAIKU_CLAUDE_CLI_BOARD_H
#define HAIKU_CLAUDE_CLI_BOARD_H

#include <ctime>
#include <functional>
#include <string>
#include <vector>

// board — tasks for the team, as files (docs/TABS_PLAN.md §13.4).
//
// The asynchronous half of delegation. Ask is synchronous: the asker
// waits. A task is posted and waited for by nobody: it sits on the board
// until the user runs it (or, later, until its assignee is allowed to
// run their own). Tasks live under <project root>/.claude/board/, one
// file each, because a board is project state — unlike a face — and
// belongs with the project, in the repo if the user wants.
//
// A task file is the request as plain text; everything the board shows
// or filters on is a BFS attribute (all claude:*, indexed by
// EnsureIndexes): who it is for, who asked, its status, when. The Done
// note — the assignee's reply — is appended to the file body under a
// separator, so the file reads as a record when opened by hand.
namespace board {

enum class Status { Todo, Doing, Done, Blocked };
const char* StatusName(Status s);           // "todo" / "doing" / "done" / "blocked"
bool        ParseStatus(const std::string& s, Status& out);

// The label shown to the user. Deliberately separate from StatusName():
// that one is written to a BFS attribute and parsed back, so it can never
// change without orphaning every task already on disk. This one is free
// to read however it reads best.
const char* StatusLabel(Status s);          // "To do" / "In progress" / …

struct Task {
	std::string path;       // absolute path of the .task file
	std::string title;      // first line of the request, capped
	std::string request;    // full body (without the Done note)
	std::string result;     // the Done note, "" until done
	std::string assignee;   // claude:assignee — a person's name; "" = anyone
	std::string from;       // claude:from — who posted it ("" = the user)
	// claude:task_id — the id of the running task this card records, the
	// one StartTask returned. "" for a card nothing runs (Assign's).
	std::string taskId;
	Status      status = Status::Todo;
	time_t      created  = 0;
	time_t      modified = 0;
	// When the Done note was written. Separate from `modified`, which
	// SetStatus and Reassign rewrite — dragging a card between columns
	// bumps that, so it cannot order a history. 0 = not done (or done
	// before this attribute existed; fall back to `modified`).
	time_t      completed = 0;
	// Read state, per message: a task carries two (the request and the
	// reply) and they are read at different times. Absent = unread.
	bool        readRequest = false;
	bool        readReply   = false;
};

// <root>/.claude/board — created on first Post.
std::string Dir(const std::string& projectRoot);

// Create a task. Returns its path, or "" on failure.
//
// `initial` is the status it lands in. Assign leaves it at the default,
// Todo: its cards wait for the user to start them. A task that is
// ALREADY running when the card is written — StartTask handing work to a
// person — passes Doing, so the board never shows "To do" for work in
// flight. Posting with the status it should have avoids a second write,
// and so a second node-monitor event for a change that never happened.
//
// `taskId`, when given, names the running task the card records. It is
// written as the claude:task_id attribute AND as one "Task: <id>" line
// after the request, in the same write as the card itself, so it is there
// from the first moment and not only once the task finishes. The line is
// what survives a copy to a filesystem without attributes and what the
// board view shows. Empty (Assign) writes neither: the card is unchanged.
std::string Post(const std::string& projectRoot, const std::string& request,
                 const std::string& assignee, const std::string& from,
                 Status initial = Status::Todo,
                 const std::string& taskId = std::string());

// All tasks on a project's board, newest first. Empty if there is none.
std::vector<Task> List(const std::string& projectRoot);

// Read one task fully (List() fills everything but `request`/`result`
// from attributes; this reads the body too).
bool Read(const std::string& path, Task& out);

// Transitions. Done takes the assignee's reply as the Done note.
bool SetStatus(const std::string& path, Status status);
bool SetDone(const std::string& path, const std::string& result);

// Close a task that did NOT get done: it failed, was refused, or was
// killed. The reason is appended under its own separator and the status
// goes to Blocked — the board's failed state, as used by a task run from
// the board itself.
//
// Deliberately not SetDone with an error for a note: a reader (or a
// script, or a person skimming a board) takes "---- done ----" as the
// mark of finished work, and work that did not happen must not carry it.
bool SetFailed(const std::string& path, const std::string& reason);

// Mark one of a task's two messages read or unread. `reply` picks which:
// false = the request, true = the Done note.
bool SetRead(const std::string& path, bool reply, bool read);
bool Reassign(const std::string& path, const std::string& assignee);
bool Delete(const std::string& path);

// The cards that may safely leave the feed: Done, with a closing time
// (completed, falling back to modified) before `olderThan`. Cards that
// are open, running, blocked or undatable are never offered — the feed
// is the board, so "clearing activity" must not be able to touch work
// that is still alive.
std::vector<std::string> ArchivableBefore(const std::string& projectRoot,
                                          time_t olderThan);

// Move cards into <board>/archive/, out of every view but still on disk
// with their attributes intact — List() takes only .task files from the
// board directory itself, so a subdirectory is invisible to it. Archive,
// not delete: the board is the project's task record, and "clear old
// messages" must not be the button that erases history. Returns how many
// actually moved.
int Archive(const std::string& projectRoot,
            const std::vector<std::string>& paths);

// Make the attribute indexes so the tree can query the board in O(1).
// Idempotent; called by Post.
// Reconcile cards orphaned by a quit. A card can honestly be Doing only
// while a live task in THIS process runs it (task ids never survive a
// restart), so any Doing card whose claude:task_id `isLive` does not
// recognise is work the app died under. Each such card is closed as
// failed with an "interrupted" note — without this, a crash mid-run left
// cards showing Doing forever and their jobs showing "still running".
// Cards with no task id (Assign's, waiting for the user) are never
// touched. Returns how many were reconciled.
int SweepOrphans(const std::string& projectRoot,
                 const std::function<bool(const std::string& taskId)>& isLive);

// Create the BFS indexes the board's attributes need, on the volume that
// holds `projectRoot`.
//
// The volume matters and used to be wrong: this indexed the *boot* volume
// unconditionally, while tasks live under the project root, which is
// routinely on another disk. An index on the wrong volume is not an error
// — fs_create_index succeeds, and queries against the volume that actually
// holds the files then match nothing, silently. Nothing queried the board
// until now, so the mistake had no visible effect.
void EnsureIndexes(const std::string& projectRoot);

// Every task assigned to `person`, across every mounted volume that
// supports queries — their inbox, regardless of which project the task
// was filed under.
//
// This is what the attributes are *for*, and the one board lookup a
// directory walk cannot do: the caller does not know which projects
// exist, let alone where they are mounted. Per-project listing stays with
// List(), which walks one small directory and needs no index.
//
// Returns an empty vector where queries are unavailable or the index is
// missing; it degrades to "no results", never to an error.
std::vector<Task> Assigned(const std::string& person);

} // namespace board

#endif // HAIKU_CLAUDE_CLI_BOARD_H
