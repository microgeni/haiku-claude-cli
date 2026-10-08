// schedule.cpp — see schedule.h. Attribute helpers mirror board.cpp.

#include "schedule.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <sstream>
#include <cstdio>

#ifdef __HAIKU__
#include <Directory.h>
#include <Entry.h>
#include <Node.h>
#include <NodeInfo.h>
#include <Path.h>
#include <Volume.h>
#include <fs_attr.h>
#include <fs_index.h>
#endif

#include "paths.h"

namespace schedule {

namespace {

const char* kAttrTitle      = "claude:title";
const char* kAttrAssignee   = "claude:assignee";
const char* kAttrFrom       = "claude:from";
const char* kAttrEvery      = "claude:every";
const char* kAttrAt         = "claude:at";
// Stored inverted so that absent means enabled — see Job::enabled.
const char* kAttrDisabled   = "claude:disabled";
const char* kAttrCreated    = "claude:created";
const char* kAttrQuietFrom  = "claude:quiet_from";
const char* kAttrQuietTo    = "claude:quiet_to";
const char* kAttrLastRun    = "claude:last_run";
const char* kAttrLastStatus = "claude:last_status";
const char* kAttrLastTaskId = "claude:last_task_id";
const char* kMime           = "text/x-claude-job";
const char* kExt            = ".job";

#ifdef __HAIKU__
void WriteStr(BNode& n, const char* name, const std::string& v)
{
	if (v.empty()) n.RemoveAttr(name);
	else           n.WriteAttr(name, B_STRING_TYPE, 0, v.c_str(), v.size() + 1);
}
std::string ReadStr(BNode& n, const char* name)
{
	attr_info info;
	if (n.GetAttrInfo(name, &info) != B_OK || info.size <= 0) return {};
	std::string v(static_cast<size_t>(info.size), '\0');
	n.ReadAttr(name, B_STRING_TYPE, 0, &v[0], static_cast<size_t>(info.size));
	while (!v.empty() && v.back() == '\0') v.pop_back();
	return v;
}
void WriteTime(BNode& n, const char* name, time_t t)
{
	const int64_t v = static_cast<int64_t>(t);
	n.WriteAttr(name, B_INT64_TYPE, 0, &v, sizeof(v));
}
time_t ReadTime(BNode& n, const char* name)
{
	int64_t v = 0;
	n.ReadAttr(name, B_INT64_TYPE, 0, &v, sizeof(v));
	return static_cast<time_t>(v);
}
void WriteInt(BNode& n, const char* name, int32 v)
{
	n.WriteAttr(name, B_INT32_TYPE, 0, &v, sizeof(v));
}
int32 ReadInt(BNode& n, const char* name)
{
	int32 v = 0;
	n.ReadAttr(name, B_INT32_TYPE, 0, &v, sizeof(v));
	return v;
}
// An absent attribute has to be distinguishable from a stored 0 here:
// 0 is a perfectly good quiet-hours value (midnight), and treating
// "absent" as 0 would give every job without a window a quiet period
// starting at 00:00.
int32 ReadIntOr(BNode& n, const char* name, int32 fallback)
{
	attr_info info;
	if (n.GetAttrInfo(name, &info) != B_OK) return fallback;
	int32 v = fallback;
	n.ReadAttr(name, B_INT32_TYPE, 0, &v, sizeof(v));
	return v;
}
// Writing -1 removes the attribute, so "no quiet window" is the absence
// of one rather than a sentinel every reader has to remember.
void WriteIntOrClear(BNode& n, const char* name, int32 v)
{
	if (v < 0) { n.RemoveAttr(name); return; }
	n.WriteAttr(name, B_INT32_TYPE, 0, &v, sizeof(v));
}
void WriteFlag(BNode& n, const char* name, bool v)
{
	if (!v) { n.RemoveAttr(name); return; }
	const bool t = true;
	n.WriteAttr(name, B_BOOL_TYPE, 0, &t, sizeof(t));
}
bool ReadFlag(BNode& n, const char* name)
{
	bool v = false;
	n.ReadAttr(name, B_BOOL_TYPE, 0, &v, sizeof(v));
	return v;
}
#endif

std::string Slurp(const std::string& path)
{
	std::ifstream in(path);
	std::stringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

// A label, not a description. A job is given an explicit title, so this
// only has to cope with one that is overlong or empty — unlike the
// board, which derives a title from a whole request.
constexpr size_t kTitleMax = 56;

std::string TitleOf(const std::string& raw, const std::string& prompt)
{
	std::string t = raw.substr(0, raw.find('\n'));
	if (t.empty()) t = prompt.substr(0, prompt.find('\n'));
	while (!t.empty() && (t.back() == ' ' || t.back() == '\r')) t.pop_back();
	if (t.size() > kTitleMax) {
		t.resize(kTitleMax);
		const size_t space = t.find_last_of(' ');
		if (space != std::string::npos && space >= kTitleMax / 2)
			t.resize(space);
		// Never split a multibyte character: a cut landing inside one
		// would leave invalid UTF-8 for the view to draw.
		while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80)
			t.pop_back();
		while (!t.empty() && (t.back() == ' ' || t.back() == ',' || t.back() == ';'))
			t.pop_back();
		t += "\xE2\x80\xA6";
	}
	return t.empty() ? "(untitled job)" : t;
}

// Minutes past local midnight for an absolute time.
int MinutesOfDay(time_t when)
{
	struct tm t {};
	localtime_r(&when, &t);
	return t.tm_hour * 60 + t.tm_min;
}

// Normalise a quiet pair: both ends must be present, in range, and
// different, or there is no window at all. Equal ends would read as
// "quiet all day" — a job that never runs and never says why — so they
// are rejected rather than honoured.
void NormaliseQuiet(int& from, int& to)
{
	const bool ok = from >= 0 && from < 24 * 60 && to >= 0 && to < 24 * 60
	             && from != to;
	if (!ok) { from = -1; to = -1; }
}

} // namespace


// A time of day only means something if the interval lands on the same
// hour each time, which it does exactly when it is a whole number of
// days. Anything else ("every 12h at 09:00") asks for two runs a day
// with one hour between them, and there is no honest answer.
bool AtIsUsableWith(int atMin, int everyMin)
{
	if (atMin < 0) return true;        // no time of day: nothing to carry
	if (atMin >= 24 * 60) return false;
	return everyMin > 0 && everyMin % (24 * 60) == 0;
}


namespace {

// Drop a time of day the interval cannot carry, rather than store a
// contradiction that every reader would then have to second-guess.
void NormaliseAt(int& atMin, int everyMin)
{
	if (!AtIsUsableWith(atMin, everyMin)) atMin = -1;
}

} // namespace


bool InQuietHours(const Job& job, time_t when)
{
	if (job.quietFrom < 0 || job.quietTo < 0) return false;
	if (job.quietFrom == job.quietTo) return false;
	const int m = MinutesOfDay(when);
	if (job.quietFrom < job.quietTo) {
		// An ordinary window within one day: 02:00–09:00.
		return m >= job.quietFrom && m < job.quietTo;
	}
	// The window crosses midnight: 22:00–06:00 is quiet when it is AFTER
	// the start or BEFORE the end, which is the union of two ranges, not
	// the span between them. Getting this backwards gives a job that
	// either never runs or never pauses.
	return m >= job.quietFrom || m < job.quietTo;
}


namespace {

// The first moment at or after `when` that is outside the quiet window.
// Computed on the local calendar rather than by adding seconds, so a DST
// change does not shift the window off the wall-clock hours the user
// asked for.
time_t QuietEndAfter(const Job& job, time_t when)
{
	if (!InQuietHours(job, when)) return when;
	struct tm t {};
	localtime_r(&when, &t);
	t.tm_hour  = job.quietTo / 60;
	t.tm_min   = job.quietTo % 60;
	t.tm_sec   = 0;
	t.tm_isdst = -1;            // let mktime resolve DST for that wall time
	time_t end = std::mktime(&t);
	if (end <= when) {
		// Today's end time has already passed, which is the normal case
		// for a window that crosses midnight. mktime normalises an
		// out-of-range mday, so month and year ends need no special care.
		t.tm_mday += 1;
		t.tm_isdst = -1;
		end = std::mktime(&t);
	}
	return end;
}

} // namespace


bool ParseTimeOfDay(const std::string& text, int& minutesOut)
{
	std::string v;
	for (unsigned char c : text)
		if (!std::isspace(c)) v += static_cast<char>(std::tolower(c));
	// The words meaning "no window" are not typos the caller should
	// report, but they are not a time either.
	if (v.empty() || v == "none" || v == "off" || v == "never") return false;

	const size_t colon = v.find(':');
	int hours = 0, mins = 0;
	try {
		if (colon == std::string::npos) {
			hours = std::stoi(v);
		} else {
			hours = std::stoi(v.substr(0, colon));
			const std::string rest = v.substr(colon + 1);
			mins = rest.empty() ? 0 : std::stoi(rest);
		}
	} catch (...) {
		return false;
	}
	if (hours < 0 || hours > 23 || mins < 0 || mins > 59) return false;
	minutesOut = hours * 60 + mins;
	return true;
}


std::string FormatTimeOfDay(int minutes)
{
	if (minutes < 0) return {};
	char buf[16];
	std::snprintf(buf, sizeof(buf), "%02d:%02d", minutes / 60, minutes % 60);
	return buf;
}


std::string FormatQuiet(const Job& job)
{
	if (job.quietFrom < 0 || job.quietTo < 0) return {};
	return FormatTimeOfDay(job.quietFrom) + "-" + FormatTimeOfDay(job.quietTo);
}


std::string Dir(const std::string& projectRoot)
{
	if (projectRoot.empty()) return {};
	std::string base = projectRoot;
	while (base.size() > 1 && base.back() == '/') base.pop_back();
	return base + "/.claude/schedules";
}


std::string FormatEvery(int everyMin)
{
	if (everyMin <= 0)            return "never";
	if (everyMin == 60)           return "hourly";
	if (everyMin == 60 * 24)      return "daily";
	if (everyMin == 60 * 24 * 7)  return "weekly";
	if (everyMin % (60 * 24) == 0)
		return "every " + std::to_string(everyMin / (60 * 24)) + "d";
	if (everyMin % 60 == 0)
		return "every " + std::to_string(everyMin / 60) + "h";
	return "every " + std::to_string(everyMin) + "m";
}


std::string FormatCadence(const Job& job)
{
	std::string out = FormatEvery(job.everyMin);
	if (job.atMin >= 0 && AtIsUsableWith(job.atMin, job.everyMin))
		out += " at " + FormatTimeOfDay(job.atMin);
	return out;
}


namespace {

// The wall-clock time `atMin` on the calendar day of `candidate`, moved
// forward whole days until it is strictly after `after`.
//
// Computed on the local calendar, like QuietEndAfter and for the same
// reason: adding seconds would slide the job off the hour the user asked
// for at every DST change. A spring-forward hour that does not exist is
// resolved by mktime (isdst = -1) rather than skipped.
//
// The guard is not decoration. The loop only needs one or two turns for
// the day-multiple intervals this is allowed on, but a 0-minute interval
// reaching here through a hand-edited attribute would spin forever, and
// a schedule must not be able to hang the window thread.
time_t SnapToTimeOfDay(time_t candidate, int atMin, time_t after)
{
	struct tm t {};
	localtime_r(&candidate, &t);
	time_t when = 0;
	for (int guard = 0; guard < 400; ++guard) {
		t.tm_hour  = atMin / 60;
		t.tm_min   = atMin % 60;
		t.tm_sec   = 0;
		t.tm_isdst = -1;        // let mktime resolve DST for that wall time
		when = std::mktime(&t);
		if (when > after) break;
		// mktime normalised the rest of the fields, so stepping the day
		// is safe across a month or year end.
		t.tm_mday += 1;
	}
	return when;
}

} // namespace


time_t NextDue(const Job& job)
{
	if (!job.enabled || job.everyMin <= 0) return 0;
	const time_t from = job.lastRun > 0 ? job.lastRun : job.created;
	if (from <= 0) return 0;
	time_t due = from + static_cast<time_t>(job.everyMin) * 60;
	// With a time of day, the interval has only chosen the day; this
	// fixes the moment. A run that happened late — caught up after the
	// app was closed, or deferred out of quiet hours — therefore does
	// NOT push the hour later, which is the whole point of `at`.
	if (job.atMin >= 0 && AtIsUsableWith(job.atMin, job.everyMin))
		due = SnapToTimeOfDay(due, job.atMin, from);
	// A due time inside the quiet window waits for the window to end.
	// Returning the real moment rather than the suppressed one is what
	// lets the view say "in 6h" instead of "now" while nothing happens.
	return InQuietHours(job, due) ? QuietEndAfter(job, due) : due;
}


bool IsDue(const Job& job, time_t now)
{
	const time_t due = NextDue(job);
	if (due <= 0 || now < due) return false;
	// Checked again against `now`, not just against the due time: a run
	// that came due before the quiet window began — because the app was
	// closed, or the assignee was busy through it — would otherwise fire
	// in the middle of it. The clock is left alone, so the job stays
	// overdue and goes at the end of the window.
	return !InQuietHours(job, now);
}


std::string Create(const std::string& projectRoot, const std::string& title,
                   const std::string& prompt, const std::string& assignee,
                   const std::string& from, int everyMin,
                   int quietFrom, int quietTo, int atMin)
{
#ifndef __HAIKU__
	(void)projectRoot; (void)title; (void)prompt; (void)assignee;
	(void)from; (void)everyMin; (void)quietFrom; (void)quietTo; (void)atMin;
	return {};
#else
	NormaliseQuiet(quietFrom, quietTo);
	NormaliseAt(atMin, everyMin);
	const std::string dir = Dir(projectRoot);
	// A job with no interval could never run, and one with no prompt has
	// nothing to run. Refuse both here rather than write a file that the
	// timer will silently always skip.
	if (dir.empty() || prompt.empty() || everyMin <= 0) return {};
	paths::MkdirP(dir);
	EnsureIndexes(projectRoot);

	const time_t now = std::time(nullptr);
	const std::string label = TitleOf(title, prompt);

	// Filename: a slug of the title, so a job is recognisable in Tracker
	// and stays put across edits. Unlike a board card — which is one
	// event, named for its timestamp — a job is a long-lived thing the
	// user will come back to.
	std::string slug;
	for (unsigned char c : label) {
		if (std::isalnum(c)) slug += static_cast<char>(std::tolower(c));
		else if (!slug.empty() && slug.back() != '-') slug += '-';
		if (slug.size() >= 40) break;
	}
	while (!slug.empty() && slug.back() == '-') slug.pop_back();
	if (slug.empty()) slug = "job";

	std::string path = dir + "/" + slug + kExt;
	for (int i = 2; BEntry(path.c_str()).Exists() && i < 100; ++i)
		path = dir + "/" + slug + "-" + std::to_string(i) + kExt;

	{
		std::ofstream out(path, std::ios::trunc);
		if (!out) return {};
		out << prompt;
		if (prompt.back() != '\n') out << "\n";
	}

	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return {};
	WriteStr (node, kAttrTitle,    label);
	WriteStr (node, kAttrAssignee, assignee);
	WriteStr (node, kAttrFrom,     from);
	WriteInt (node, kAttrEvery,    everyMin);
	WriteIntOrClear(node, kAttrAt, atMin);
	WriteIntOrClear(node, kAttrQuietFrom, quietFrom);
	WriteIntOrClear(node, kAttrQuietTo,   quietTo);
	WriteTime(node, kAttrCreated,  now);
	BNodeInfo(&node).SetType(kMime);
	return path;
#endif
}


bool Read(const std::string& path, Job& out)
{
#ifndef __HAIKU__
	(void)path; (void)out;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	out.path       = path;
	out.prompt     = Slurp(path);
	out.title      = TitleOf(ReadStr(node, kAttrTitle), out.prompt);
	out.assignee   = ReadStr(node, kAttrAssignee);
	out.from       = ReadStr(node, kAttrFrom);
	out.everyMin   = ReadInt(node, kAttrEvery);
	out.atMin      = ReadIntOr(node, kAttrAt, -1);
	NormaliseAt(out.atMin, out.everyMin);
	out.quietFrom  = ReadIntOr(node, kAttrQuietFrom, -1);
	out.quietTo    = ReadIntOr(node, kAttrQuietTo,   -1);
	NormaliseQuiet(out.quietFrom, out.quietTo);
	out.enabled    = !ReadFlag(node, kAttrDisabled);
	out.created    = ReadTime(node, kAttrCreated);
	out.lastRun    = ReadTime(node, kAttrLastRun);
	out.lastStatus = ReadStr(node, kAttrLastStatus);
	out.lastTaskId = ReadStr(node, kAttrLastTaskId);
	return true;
#endif
}


std::vector<Job> List(const std::string& projectRoot)
{
	std::vector<Job> out;
#ifndef __HAIKU__
	(void)projectRoot;
#else
	BDirectory dir(Dir(projectRoot).c_str());
	if (dir.InitCheck() != B_OK) return out;
	const size_t extLen = std::string(kExt).size();
	BEntry entry;
	while (dir.GetNextEntry(&entry) == B_OK) {
		BPath p;
		if (entry.GetPath(&p) != B_OK) continue;
		const std::string path = p.Path();
		if (path.size() < extLen
		    || path.compare(path.size() - extLen, extLen, kExt) != 0)
			continue;
		BNode node(path.c_str());
		if (node.InitCheck() != B_OK) continue;
		Job j;
		j.path       = path;
		j.title      = TitleOf(ReadStr(node, kAttrTitle), std::string());
		j.assignee   = ReadStr(node, kAttrAssignee);
		j.from       = ReadStr(node, kAttrFrom);
		j.everyMin   = ReadInt(node, kAttrEvery);
		j.atMin      = ReadIntOr(node, kAttrAt, -1);
		NormaliseAt(j.atMin, j.everyMin);
		j.quietFrom  = ReadIntOr(node, kAttrQuietFrom, -1);
		j.quietTo    = ReadIntOr(node, kAttrQuietTo,   -1);
		NormaliseQuiet(j.quietFrom, j.quietTo);
		j.enabled    = !ReadFlag(node, kAttrDisabled);
		j.created    = ReadTime(node, kAttrCreated);
		j.lastRun    = ReadTime(node, kAttrLastRun);
		j.lastStatus = ReadStr(node, kAttrLastStatus);
		j.lastTaskId = ReadStr(node, kAttrLastTaskId);
		out.push_back(std::move(j));
	}
	// Soonest-due first, disabled last. A schedule is read to answer
	// "what happens next", so that is what the top of the list shows.
	std::sort(out.begin(), out.end(), [](const Job& a, const Job& b) {
		const time_t da = NextDue(a), db = NextDue(b);
		if ((da == 0) != (db == 0)) return db == 0;
		if (da != db) return da < db;
		return a.title < b.title;
	});
#endif
	return out;
}


std::vector<Job> Due(const std::string& projectRoot, time_t now)
{
	std::vector<Job> out;
	for (Job& j : List(projectRoot)) {
		if (IsDue(j, now)) out.push_back(std::move(j));
	}
	return out;
}


bool SetEnabled(const std::string& path, bool enabled)
{
#ifndef __HAIKU__
	(void)path; (void)enabled;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteFlag(node, kAttrDisabled, !enabled);
	// Re-enabling restarts the clock rather than counting the time spent
	// disabled: a job paused for a week should not fire the instant it
	// comes back, which is what a stale lastRun would make it do.
	if (enabled) WriteTime(node, kAttrLastRun, std::time(nullptr));
	return true;
#endif
}


bool SetInterval(const std::string& path, int everyMin)
{
#ifndef __HAIKU__
	(void)path; (void)everyMin;
	return false;
#else
	if (everyMin <= 0) return false;
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteInt(node, kAttrEvery, everyMin);
	// An interval the stored time of day cannot carry takes it with it.
	// Leaving the attribute behind would store a contradiction, and a
	// later change back to a daily interval would silently revive an
	// hour the user may have long forgotten setting.
	int at = ReadIntOr(node, kAttrAt, -1);
	if (!AtIsUsableWith(at, everyMin)) node.RemoveAttr(kAttrAt);
	return true;
#endif
}


bool SetAt(const std::string& path, int atMin)
{
#ifndef __HAIKU__
	(void)path; (void)atMin;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	// Checked against the job's OWN interval, which the caller may not
	// have in hand. Refusing here is what makes the rule unconditional
	// rather than something each call site remembers.
	if (!AtIsUsableWith(atMin, ReadInt(node, kAttrEvery))) return false;
	WriteIntOrClear(node, kAttrAt, atMin);
	return true;
#endif
}


bool SetQuietHours(const std::string& path, int quietFrom, int quietTo)
{
#ifndef __HAIKU__
	(void)path; (void)quietFrom; (void)quietTo;
	return false;
#else
	NormaliseQuiet(quietFrom, quietTo);
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteIntOrClear(node, kAttrQuietFrom, quietFrom);
	WriteIntOrClear(node, kAttrQuietTo,   quietTo);
	return true;
#endif
}


bool SetAssignee(const std::string& path, const std::string& assignee)
{
#ifndef __HAIKU__
	(void)path; (void)assignee;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteStr(node, kAttrAssignee, assignee);
	return true;
#endif
}


bool SetTitle(const std::string& path, const std::string& title)
{
#ifndef __HAIKU__
	(void)path; (void)title;
	return false;
#else
	if (title.empty()) return false;
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteStr(node, kAttrTitle, TitleOf(title, std::string()));
	return true;
#endif
}


bool SetPrompt(const std::string& path, const std::string& prompt)
{
#ifndef __HAIKU__
	(void)path; (void)prompt;
	return false;
#else
	if (prompt.empty()) return false;
	// The body is the prompt, so this rewrites the file. The attributes
	// live on the node and survive the truncation.
	std::ofstream out(path, std::ios::trunc);
	if (!out) return false;
	out << prompt;
	if (prompt.back() != '\n') out << "\n";
	return true;
#endif
}


bool Delete(const std::string& path)
{
#ifndef __HAIKU__
	(void)path;
	return false;
#else
	BEntry entry(path.c_str());
	return entry.InitCheck() == B_OK && entry.Remove() == B_OK;
#endif
}


bool NoteRun(const std::string& path, time_t when, const std::string& taskId)
{
#ifndef __HAIKU__
	(void)path; (void)when; (void)taskId;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteTime(node, kAttrLastRun, when);
	WriteStr (node, kAttrLastTaskId, taskId);
	// The previous run's verdict is not this run's; clear it so the view
	// cannot show a stale "ok" against a run still in flight.
	WriteStr (node, kAttrLastStatus, std::string());
	return true;
#endif
}


bool NoteOutcome(const std::string& path, const std::string& status)
{
#ifndef __HAIKU__
	(void)path; (void)status;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteStr(node, kAttrLastStatus, status);
	return true;
#endif
}


void EnsureIndexes(const std::string& projectRoot)
{
#ifdef __HAIKU__
	// The volume that holds the jobs, not the boot volume: a project on a
	// second disk would otherwise index a device that holds none of them,
	// and fs_create_index would succeed while every query matched nothing.
	const std::string dir = Dir(projectRoot);
	if (dir.empty()) return;

	BEntry entry(dir.c_str());
	if (!entry.Exists()) entry.SetTo(projectRoot.c_str());
	if (!entry.Exists()) return;

	entry_ref ref;
	if (entry.GetRef(&ref) != B_OK) return;

	BVolume vol(ref.device);
	if (vol.InitCheck() != B_OK || !vol.KnowsQuery()) return;

	fs_create_index(vol.Device(), kAttrAssignee, B_STRING_TYPE, 0);
	fs_create_index(vol.Device(), kAttrTitle,    B_STRING_TYPE, 0);
	fs_create_index(vol.Device(), kAttrFrom,     B_STRING_TYPE, 0);
	// Already-present indexes return EEXIST, the normal case, ignored.
#else
	(void)projectRoot;
#endif
}

} // namespace schedule
