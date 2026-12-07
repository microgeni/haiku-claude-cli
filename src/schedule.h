#ifndef HAIKU_CLAUDE_CLI_SCHEDULE_H
#define HAIKU_CLAUDE_CLI_SCHEDULE_H

#include <ctime>
#include <string>
#include <vector>

// schedule — recurring work for the team, as files.
//
// The third kind of delegation. Ask runs work now and waits; Assign posts
// a card and waits for the user to start it; a scheduled job runs itself,
// again and again, with nobody present at all.
//
// This is deliberately not the same thing as a role's `schedule:`
// frontmatter, which it complements rather than replaces. That wakes a
// *person* on an interval with a generic "check in" — one clock per role,
// one implicit prompt, editable only by hand-editing the role file. A job
// here is a *named piece of work* with its own prompt, its own interval
// and its own assignee, so one person can hold several, and the user can
// see and change them in the GUI.
//
// Jobs live under <project root>/.claude/schedules/, one file each,
// because — like the board — a schedule is project state and belongs with
// the project, in the repo if the user wants it there. The file body is
// the prompt, verbatim, so it reads as the request when opened by hand;
// everything the view lists or filters on is an indexed claude:*
// attribute.
namespace schedule {

struct Job {
	std::string path;       // absolute path of the .job file
	std::string title;      // claude:title — the label the view shows
	std::string prompt;     // file body — what the assignee is asked to do
	std::string assignee;   // claude:assignee — a person's name, or a role
	std::string from;       // claude:from — who created it ("" = the user)

	// claude:every — the interval in minutes. Always > 0 for a job on
	// disk: a zero interval means "never", which is what `enabled` is
	// for, so Create() refuses it rather than storing a job that cannot
	// run.
	int everyMin = 0;

	// claude:at — the time of day the job runs, as minutes past local
	// midnight; -1 for an interval-only job. This is the difference
	// between "every 24 hours" and "every day at 09:00".
	//
	// Without it the interval is measured from the LAST RUN, so a daily
	// job drifts: miss a run because the app was closed, or have one
	// deferred out of quiet hours, and every later run moves by that
	// much, permanently. With it the interval only decides WHICH day is
	// next and this decides the moment, so a late or skipped run is
	// caught up once and the job returns to its hour (see NextDue).
	//
	// Only meaningful for an interval that is a whole number of days:
	// "every 12h at 09:00" asks for two runs a day with one hour, which
	// has no answer. Create() and SetAt() normalise it away rather than
	// store a contradiction, and their callers refuse it with a message.
	int atMin = -1;

	// An optional window of the day during which the job does NOT run,
	// as minutes past local midnight. -1 on either = no quiet window.
	//
	// Both ends are needed for a window to apply, and they must differ:
	// from == to would be read as "quiet all day", which is a job that
	// silently never runs, so it is normalised away at creation instead.
	// A window may cross midnight (22:00–06:00), which is why this is a
	// pair of times and not a single "skip before" value.
	//
	// A run that falls inside the window is DEFERRED, not skipped:
	// `lastRun` is left alone, so the job is overdue when the window ends
	// and fires once then, rather than losing that run entirely.
	int quietFrom = -1;     // claude:quiet_from
	int quietTo   = -1;     // claude:quiet_to

	// Whether the job is live. Stored inverted, as claude:disabled, so
	// that *absent* means enabled: a job is created to be run, and the
	// common case should need no attribute written. The board's read
	// flags use the same idiom for the same reason.
	bool enabled = true;

	time_t created = 0;     // claude:created

	// When the job last actually started, and how that run ended. 0 =
	// never run, in which case `created` starts its clock (see NextDue).
	time_t      lastRun = 0;        // claude:last_run
	std::string lastStatus;         // claude:last_status — "ok" / "failed"
	std::string lastTaskId;         // claude:last_task_id — its board card's task
};

// <root>/.claude/schedules — created on first Create().
std::string Dir(const std::string& projectRoot);

// Create a job. Returns its path, or "" on failure.
//
// `everyMin` must be > 0; pass a value from agents::ParseSchedule() so
// the interval vocabulary stays shared. A new job is enabled and has
// never run, so its first run falls one interval after creation — not
// immediately, which would make creating a job during a conversation
// fire it inside that same conversation. With `atMin` set, that first
// run is the first occurrence of that hour at least one interval away.
//
// `atMin` is dropped unless `everyMin` is a whole number of days — see
// Job::atMin. Validate before calling if the caller wants to say so.
std::string Create(const std::string& projectRoot, const std::string& title,
                   const std::string& prompt, const std::string& assignee,
                   const std::string& from, int everyMin,
                   int quietFrom = -1, int quietTo = -1, int atMin = -1);

// Whether `atMin` can apply to `everyMin` — i.e. the interval is a whole
// number of days. The one place that rule lives; the dialog and the
// Schedule tool both ask before reporting it to the user.
bool AtIsUsableWith(int atMin, int everyMin);

// Every job on a project's schedule, soonest-due first, with disabled
// jobs last. Does not read prompts; use Read() for that.
std::vector<Job> List(const std::string& projectRoot);

// Read one job fully, including its prompt body.
bool Read(const std::string& path, Job& out);

// When this job should next run, as an absolute time. A job that has
// never run counts from `created`, so the interval means the same thing
// on the first run as on every later one. Returns 0 for a job that is
// disabled or has no usable interval — i.e. one that is never due.
//
// With a time of day set (Job::atMin) the interval chooses the day and
// the time of day fixes the moment, computed on the local calendar so it
// stays on the user's wall clock across a DST change. The result is
// always strictly after the last run, so a job cannot fire twice for one
// slot.
//
// A due time landing inside the quiet window is pushed to the moment the
// window ends, so this is what the view can honestly show as "next run"
// rather than a time at which nothing will happen.
time_t NextDue(const Job& job);

// Whether `when` falls inside the job's quiet window. False when it has
// none. Handles a window that crosses midnight.
bool InQuietHours(const Job& job, time_t when);

// The job's quiet window as "02:00-09:00", or "" when it has none.
std::string FormatQuiet(const Job& job);

// Parse a time of day — "02:00", "2:00", "9" — to minutes past midnight.
// Returns false for anything it does not understand, including the empty
// string and the words that mean "no window" ("none", "off").
bool ParseTimeOfDay(const std::string& text, int& minutesOut);

// Minutes past midnight as "02:00".
std::string FormatTimeOfDay(int minutes);

// Whether the job should run at `now`. Enabled, has an interval, and
// NextDue() has passed.
bool IsDue(const Job& job, time_t now);

// The jobs due at `now`, in the order they should be started. A
// convenience for the project timer, which wants only this.
std::vector<Job> Due(const std::string& projectRoot, time_t now);

// Mutations. Each rewrites exactly the one attribute it names, so two
// edits from different places cannot clobber each other's fields.
bool SetEnabled(const std::string& path, bool enabled);
bool SetInterval(const std::string& path, int everyMin);
// Set or clear the job's time of day. Pass -1 to clear it. Refuses a
// time the job's own interval cannot carry (AtIsUsableWith), so the file
// can never hold "every 12h at 09:00".
bool SetAt(const std::string& path, int atMin);
// Set or clear the quiet window. Pass -1 for both to clear it.
bool SetQuietHours(const std::string& path, int quietFrom, int quietTo);
bool SetAssignee(const std::string& path, const std::string& assignee);
bool SetTitle(const std::string& path, const std::string& title);
bool SetPrompt(const std::string& path, const std::string& prompt);
bool Delete(const std::string& path);

// Record that a run started. Called when the job is dispatched, not when
// it finishes: the interval is measured from the start, so a job whose
// run takes longer than its interval does not immediately run again.
bool NoteRun(const std::string& path, time_t when, const std::string& taskId);

// Record how the last run ended ("ok" / "failed"). Separate from
// NoteRun because the outcome arrives much later, on another thread.
bool NoteOutcome(const std::string& path, const std::string& status);

// Human-readable interval, for the view and the tools: "every 30m",
// "every 2h", "hourly", "daily".
std::string FormatEvery(int everyMin);

// The job's whole cadence in words: "daily at 09:00", "every 30m". What
// the view, the tool replies and the board card should all say, so one
// job is never described two ways.
std::string FormatCadence(const Job& job);

// Create the BFS indexes the jobs' attributes need, on the volume that
// holds `projectRoot` — not the boot volume, which is routinely a
// different disk and would index silently uselessly. Idempotent; called
// by Create().
void EnsureIndexes(const std::string& projectRoot);

} // namespace schedule

#endif // HAIKU_CLAUDE_CLI_SCHEDULE_H
