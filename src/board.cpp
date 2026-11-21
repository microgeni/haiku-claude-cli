// board.cpp — see board.h. Attribute helpers mirror session_store.cpp.

#include "board.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <unistd.h>

#ifdef __HAIKU__
#include <Directory.h>
#include <Entry.h>
#include <Node.h>
#include <NodeInfo.h>
#include <Path.h>
#include <Query.h>
#include <Volume.h>
#include <VolumeRoster.h>
#include <fs_attr.h>
#include <fs_index.h>
#endif

#include "paths.h"

namespace board {

namespace {

const char* kAttrAssignee = "claude:assignee";
const char* kAttrFrom     = "claude:from";
// The running task a card records (StartTask handed to a person). Written
// at creation, so the card names its task while the task is still running.
const char* kAttrTaskId   = "claude:task_id";
const char* kAttrStatus   = "claude:status";
const char* kAttrTitle    = "claude:title";
const char* kAttrCreated  = "claude:created";
const char* kAttrModified = "claude:modified";
// Written once, by SetDone. `modified` is rewritten by every status
// change and reassignment, so it answers "when was this card last
// touched", not "when was the reply written" — the second is what an
// activity history has to sort on.
const char* kAttrCompleted = "claude:completed";
// Read state, per message rather than per task: a task carries two —
// the request and the reply — and they are read at different times.
// Absent = unread, so nothing has to be written for the common case and
// a task arrives unread by construction.
const char* kAttrReadRequest = "claude:read_request";
const char* kAttrReadReply   = "claude:read_reply";
const char* kMime         = "text/x-claude-task";
const char* kDoneSep      = "\n\n---- done ----\n";
// The same idea for work that did not get done. A separate separator
// rather than a Done note that happens to contain an error: "done" is
// what a reader skims a card for, and a failed task must not carry it.
const char* kFailSep      = "\n\n---- failed ----\n";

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

// A title, not a description: the first line of the request, cut down to
// something that reads as a label on a card.
//
// The raw first line is routinely a whole paragraph — agents post entire
// prompts as requests and users type sentences — so an 80-character cap
// still yielded a description. Stopping at the first real sentence end,
// then at a word boundary, gives a label instead of a truncated essay.
//
// Applied on read as well as at Post time, so boards written before the
// cap shrank still show short titles; it is a no-op on one already short.
constexpr size_t kTitleMax = 56;

std::string TitleOf(const std::string& request)
{
	std::string t = request.substr(0, request.find('\n'));

	// A leading markdown heading marker is markup, not part of the title:
	// "# Fix the parser" is already titled.
	size_t hashes = 0;
	while (hashes < t.size() && t[hashes] == '#') ++hashes;
	if (hashes > 0 && hashes < t.size() && t[hashes] == ' ')
		t.erase(0, hashes + 1);

	while (!t.empty() && (t.back() == ' ' || t.back() == '\r')) t.pop_back();

	// Cut at the first sentence end, when there is one early enough to be
	// a title on its own. The punctuation must be followed by a space or
	// the line end, which is what keeps "v1.2" and "e.g." from cutting
	// the line down to a fragment.
	for (size_t i = 0; i < t.size() && i < kTitleMax; ++i) {
		if (t[i] != '.' && t[i] != '!' && t[i] != '?') continue;
		if (i + 1 < t.size() && t[i + 1] != ' ') continue;
		if (i < 12) continue;
		t.resize(i);        // Keep the sentence, drop its full stop.
		break;
	}

	if (t.size() > kTitleMax) {
		t.resize(kTitleMax);
		// Back up to a word boundary so the cut does not land mid-word,
		// but only if that leaves a useful amount of the line.
		const size_t space = t.find_last_of(' ');
		if (space != std::string::npos && space >= kTitleMax / 2)
			t.resize(space);
		// Then off any UTF-8 continuation byte, so a cut can never split
		// a multibyte character and leave invalid text behind.
		while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80)
			t.pop_back();
		while (!t.empty() && (t.back() == ' ' || t.back() == ',' || t.back() == ';'))
			t.pop_back();
		t += "\xE2\x80\xA6";
	}
	return t.empty() ? "(untitled task)" : t;
}

} // namespace


const char* StatusName(Status s)
{
	switch (s) {
	case Status::Todo:    return "todo";
	case Status::Doing:   return "doing";
	case Status::Done:    return "done";
	case Status::Blocked: return "blocked";
	}
	return "todo";
}

const char* StatusLabel(Status s)
{
	switch (s) {
	case Status::Todo:    return "To do";
	case Status::Doing:   return "In progress";
	case Status::Done:    return "Done";
	case Status::Blocked: return "Blocked";
	}
	return "To do";
}

bool ParseStatus(const std::string& s, Status& out)
{
	if (s == "todo")    { out = Status::Todo;    return true; }
	if (s == "doing")   { out = Status::Doing;   return true; }
	if (s == "done")    { out = Status::Done;    return true; }
	if (s == "blocked") { out = Status::Blocked; return true; }
	return false;
}

std::string Dir(const std::string& projectRoot)
{
	if (projectRoot.empty()) return {};
	std::string base = projectRoot;
	while (base.size() > 1 && base.back() == '/') base.pop_back();
	return base + "/.claude/board";
}

std::string Post(const std::string& projectRoot, const std::string& request,
                 const std::string& assignee, const std::string& from,
                 Status initial, const std::string& taskId)
{
#ifndef __HAIKU__
	(void)projectRoot; (void)request; (void)assignee; (void)from;
	(void)initial; (void)taskId;
	return {};
#else
	const std::string dir = Dir(projectRoot);
	if (dir.empty() || request.empty()) return {};
	paths::MkdirP(dir);
	EnsureIndexes(projectRoot);

	// Filename: timestamp plus a slug of the title, like sessions. A
	// collision within one second gets a numeric suffix.
	const time_t now = std::time(nullptr);
	char stamp[32];
	std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
	std::string slug;
	for (unsigned char c : TitleOf(request)) {
		if (std::isalnum(c)) slug += static_cast<char>(std::tolower(c));
		else if (!slug.empty() && slug.back() != '-') slug += '-';
		if (slug.size() >= 40) break;
	}
	while (!slug.empty() && slug.back() == '-') slug.pop_back();
	std::string path = dir + "/" + stamp + (slug.empty() ? "" : "-" + slug) + ".task";
	for (int i = 2; BEntry(path.c_str()).Exists() && i < 100; ++i)
		path = dir + "/" + stamp + "-" + slug + "-" + std::to_string(i) + ".task";

	{
		std::ofstream out(path, std::ios::trunc);
		if (!out) return {};
		out << request;
		if (request.back() != '\n') out << "\n";
		// One visible line, after the request so the card still leads with
		// the work. It is part of the request as far as Read() goes, which
		// is what keeps it through the Done/failed rewrite.
		if (!taskId.empty()) out << "\nTask: " << taskId << "\n";
	}

	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return {};
	WriteStr (node, kAttrTitle,    TitleOf(request));
	WriteStr (node, kAttrAssignee, assignee);
	WriteStr (node, kAttrFrom,     from);
	WriteStr (node, kAttrTaskId,   taskId);
	WriteStr (node, kAttrStatus,   StatusName(initial));
	WriteTime(node, kAttrCreated,  now);
	WriteTime(node, kAttrModified, now);
	BNodeInfo(&node).SetType(kMime);
	return path;
#endif
}

std::vector<Task> List(const std::string& projectRoot)
{
	std::vector<Task> out;
#ifndef __HAIKU__
	(void)projectRoot;
#else
	BDirectory dir(Dir(projectRoot).c_str());
	if (dir.InitCheck() != B_OK) return out;
	BEntry entry;
	while (dir.GetNextEntry(&entry) == B_OK) {
		BPath p;
		if (entry.GetPath(&p) != B_OK) continue;
		const std::string path = p.Path();
		if (path.size() < 5 || path.compare(path.size() - 5, 5, ".task") != 0)
			continue;
		BNode node(path.c_str());
		if (node.InitCheck() != B_OK) continue;
		Task t;
		t.path     = path;
		t.title    = TitleOf(ReadStr(node, kAttrTitle));
		t.assignee = ReadStr(node, kAttrAssignee);
		t.from     = ReadStr(node, kAttrFrom);
		t.taskId   = ReadStr(node, kAttrTaskId);
		ParseStatus(ReadStr(node, kAttrStatus), t.status);
		t.created  = ReadTime(node, kAttrCreated);
		t.modified = ReadTime(node, kAttrModified);
		t.completed = ReadTime(node, kAttrCompleted);
		t.readRequest = ReadFlag(node, kAttrReadRequest);
		t.readReply   = ReadFlag(node, kAttrReadReply);
		out.push_back(std::move(t));
	}
	std::sort(out.begin(), out.end(), [](const Task& a, const Task& b) {
		return a.modified > b.modified;
	});
#endif
	return out;
}

bool Read(const std::string& path, Task& out)
{
#ifndef __HAIKU__
	(void)path; (void)out;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	out.path     = path;
	out.title    = TitleOf(ReadStr(node, kAttrTitle));
	out.assignee = ReadStr(node, kAttrAssignee);
	out.from     = ReadStr(node, kAttrFrom);
	out.taskId   = ReadStr(node, kAttrTaskId);
	ParseStatus(ReadStr(node, kAttrStatus), out.status);
	out.created  = ReadTime(node, kAttrCreated);
	out.modified = ReadTime(node, kAttrModified);
	out.completed = ReadTime(node, kAttrCompleted);
	out.readRequest = ReadFlag(node, kAttrReadRequest);
	out.readReply   = ReadFlag(node, kAttrReadReply);
	const std::string body = Slurp(path);
	// Either separator ends the request: whichever appears first is where
	// the outcome note begins. A card carries at most one of them, but
	// looking for both means a failed card reads back with its reason in
	// `result` rather than silently glued onto the request text.
	const size_t done = body.find(kDoneSep);
	const size_t fail = body.find(kFailSep);
	const size_t sep  = std::min(done, fail);
	const size_t sepLen = (sep == std::string::npos) ? 0
	                    : (sep == done ? std::string(kDoneSep).size()
	                                   : std::string(kFailSep).size());
	if (sep == std::string::npos) {
		out.request = body;
		out.result.clear();
	} else {
		out.request = body.substr(0, sep);
		out.result  = body.substr(sep + sepLen);
	}
	return true;
#endif
}

bool SetStatus(const std::string& path, Status status)
{
#ifndef __HAIKU__
	(void)path; (void)status;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteStr (node, kAttrStatus,   StatusName(status));
	WriteTime(node, kAttrModified, std::time(nullptr));
	return true;
#endif
}

namespace {

// Append an outcome note under `sep`, replacing any note already there so
// a re-run does not stack them, and stamp `completed`. Shared by SetDone
// and SetFailed: the only difference between closing a task well and
// badly is the separator and the status it ends in.
bool CloseWithNote(const std::string& path, const char* sep,
                   const std::string& note)
{
#ifndef __HAIKU__
	(void)path; (void)sep; (void)note;
	return false;
#else
	Task t;
	if (!Read(path, t)) return false;      // Read() strips any previous note.
	{
		std::ofstream out(path, std::ios::trunc);
		if (!out) return false;
		out << t.request;
		if (!t.request.empty() && t.request.back() != '\n') out << "\n";
		out << sep << note;
		if (!note.empty() && note.back() != '\n') out << "\n";
	}
	// Before SetStatus, which rewrites `modified`: this is the timestamp
	// that survives a later drag between columns.
	{
		BNode node(path.c_str());
		if (node.InitCheck() == B_OK)
			WriteTime(node, kAttrCompleted, std::time(nullptr));
	}
	return true;
#endif
}

}  // namespace

bool SetDone(const std::string& path, const std::string& result)
{
	if (!CloseWithNote(path, kDoneSep, result)) return false;
	return SetStatus(path, Status::Done);
}

bool SetFailed(const std::string& path, const std::string& reason)
{
	if (!CloseWithNote(path, kFailSep, reason)) return false;
	// Blocked, not Done: the board's existing failed state, the same one a
	// task run from the board lands in when its turn fails.
	return SetStatus(path, Status::Blocked);
}

bool SetRead(const std::string& path, bool reply, bool read)
{
#ifndef __HAIKU__
	(void)path; (void)reply; (void)read;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	// Deliberately does NOT touch `modified`: reading a message is not a
	// change to the task, and bumping it would reorder the board (which
	// sorts on it) every time the user clicked a row.
	WriteFlag(node, reply ? kAttrReadReply : kAttrReadRequest, read);
	return true;
#endif
}

bool Reassign(const std::string& path, const std::string& assignee)
{
#ifndef __HAIKU__
	(void)path; (void)assignee;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteStr (node, kAttrAssignee, assignee);
	WriteTime(node, kAttrModified, std::time(nullptr));
	return true;
#endif
}

bool Delete(const std::string& path)
{
	if (path.empty()) return false;
	return std::remove(path.c_str()) == 0;
}


std::vector<std::string> ArchivableBefore(const std::string& projectRoot,
                                          time_t olderThan)
{
	std::vector<std::string> out;
	for (const Task& t : List(projectRoot)) {
		if (t.status != Status::Done) continue;
		// `completed` orders history; `modified` only stands in for cards
		// done before that attribute existed. A card with neither is
		// undatable and stays — archiving what cannot be aged would make
		// "older than a week" quietly mean "everything".
		const time_t closed = t.completed ? t.completed : t.modified;
		if (closed <= 0 || closed >= olderThan) continue;
		out.push_back(t.path);
	}
	return out;
}


int Archive(const std::string& projectRoot,
            const std::vector<std::string>& paths)
{
	if (projectRoot.empty() || paths.empty()) return 0;
	const std::string dir = Dir(projectRoot) + "/archive";
	if (!paths::MkdirP(dir)) return 0;

	int moved = 0;
	for (const std::string& path : paths) {
		const size_t slash = path.rfind('/');
		if (slash == std::string::npos) continue;
		std::string dest = dir + path.substr(slash);
		// A same-named card may already be archived (titles make the
		// filenames, and titles repeat). Uniquify rather than overwrite:
		// an archive that silently eats an older record is a shredder
		// with a friendlier name.
		for (int i = 2; access(dest.c_str(), F_OK) == 0 && i < 100; ++i) {
			dest = dir + path.substr(slash);
			const size_t ext = dest.rfind(".task");
			dest.insert(ext, "-" + std::to_string(i));
		}
		// rename(2), not copy: same volume, so the BFS attributes — which
		// are most of what a card is — travel with the inode.
		if (std::rename(path.c_str(), dest.c_str()) == 0) ++moved;
	}
	return moved;
}

int SweepOrphans(const std::string& projectRoot,
                 const std::function<bool(const std::string&)>& isLive)
{
	int swept = 0;
	for (const Task& t : List(projectRoot)) {
		if (t.status != Status::Doing) continue;
		if (t.taskId.empty()) continue;            // Assign's: user-driven
		if (isLive && isLive(t.taskId)) continue;  // genuinely running
		if (SetFailed(t.path, "(interrupted â the app quit "
		                      "while this ran)"))
			++swept;
	}
	return swept;
}


void EnsureIndexes(const std::string& projectRoot)
{
#ifdef __HAIKU__
	// The volume that holds the tasks, not the boot volume: a project on
	// a second disk indexed the wrong device, so every query against the
	// device actually holding the files matched nothing.
	const std::string dir = Dir(projectRoot);
	if (dir.empty()) return;

	// The board directory may not exist yet; fall back to the project
	// root, which does. Either resolves to the same volume.
	BEntry entry(dir.c_str());
	if (!entry.Exists()) entry.SetTo(projectRoot.c_str());
	if (!entry.Exists()) return;

	entry_ref ref;
	if (entry.GetRef(&ref) != B_OK) return;

	BVolume vol(ref.device);
	if (vol.InitCheck() != B_OK || !vol.KnowsQuery()) return;

	fs_create_index(vol.Device(), kAttrAssignee, B_STRING_TYPE, 0);
	fs_create_index(vol.Device(), kAttrFrom,     B_STRING_TYPE, 0);
	fs_create_index(vol.Device(), kAttrStatus,   B_STRING_TYPE, 0);
	fs_create_index(vol.Device(), kAttrTitle,    B_STRING_TYPE, 0);
	fs_create_index(vol.Device(), kAttrTaskId,   B_STRING_TYPE, 0);
	// Already-present indexes return EEXIST, which is the normal case and
	// deliberately ignored.
#else
	(void)projectRoot;
#endif
}


std::vector<Task> Assigned(const std::string& person)
{
	std::vector<Task> out;
#ifndef __HAIKU__
	(void)person;
#else
	if (person.empty()) return out;

	BVolumeRoster roster;
	BVolume vol;
	roster.Rewind();
	while (roster.GetNextVolume(&vol) == B_OK) {
		// Non-BFS volumes (and anything mounted read-only without an
		// index) simply contribute nothing.
		if (vol.InitCheck() != B_OK || !vol.KnowsQuery()) continue;

		BQuery query;
		if (query.SetVolume(&vol) != B_OK) continue;
		query.PushAttr(kAttrAssignee);
		query.PushString(person.c_str(), true);   // case-insensitive
		query.PushOp(B_EQ);
		if (query.Fetch() != B_OK) continue;      // no index on this volume

		BEntry entry;
		while (query.GetNextEntry(&entry) == B_OK) {
			BPath p;
			if (entry.GetPath(&p) != B_OK) continue;
			Task t;
			if (Read(p.Path(), t)) out.push_back(std::move(t));
		}
	}

	std::sort(out.begin(), out.end(), [](const Task& a, const Task& b) {
		return a.modified > b.modified;
	});
#endif
	return out;
}

} // namespace board
