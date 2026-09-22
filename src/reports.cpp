// reports.cpp — see reports.h. Attribute helpers mirror board.cpp.

#include "reports.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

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

namespace reports {

namespace {

const char* kAttrTitle    = "claude:title";
const char* kAttrFrom     = "claude:from";
const char* kAttrCreated  = "claude:created";
const char* kAttrModified = "claude:modified";
// Absent = unread. Nothing is written for the common case, so a report
// arrives unread without the writer having to say so.
const char* kAttrRead     = "claude:read";
// text/markdown rather than a private type: these files are meant to be
// useful outside this program, and Haiku will open them in an editor.
const char* kMime         = "text/markdown";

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

constexpr size_t kTitleMax = 56;

// A label for the list, derived from the body when the writer gave no
// title. The first Markdown heading is the obvious candidate and is what
// a written report almost always opens with; failing that, the first
// non-empty line.
std::string TitleOf(const std::string& markdown)
{
	std::string line;
	std::istringstream in(markdown);
	while (std::getline(in, line)) {
		while (!line.empty() && (line.back() == ' ' || line.back() == '\r'))
			line.pop_back();
		if (line.empty()) continue;

		size_t hashes = 0;
		while (hashes < line.size() && line[hashes] == '#') ++hashes;
		if (hashes > 0 && hashes < line.size() && line[hashes] == ' ')
			line.erase(0, hashes + 1);
		break;
	}
	while (!line.empty() && (line.back() == ' ' || line.back() == '\r'))
		line.pop_back();

	if (line.size() > kTitleMax) {
		line.resize(kTitleMax);
		const size_t space = line.find_last_of(' ');
		if (space != std::string::npos && space >= kTitleMax / 2)
			line.resize(space);
		// Off any UTF-8 continuation byte, so a cut can never split a
		// multibyte character and leave invalid text behind.
		while (!line.empty()
		       && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80)
			line.pop_back();
		while (!line.empty() && (line.back() == ' ' || line.back() == ','))
			line.pop_back();
		line += "\xE2\x80\xA6";
	}
	return line.empty() ? "(untitled report)" : line;
}

} // namespace


std::string Dir(const std::string& projectRoot)
{
	if (projectRoot.empty()) return {};
	std::string base = projectRoot;
	while (base.size() > 1 && base.back() == '/') base.pop_back();
	return base + "/.claude/reports";
}


std::string Write(const std::string& projectRoot, const std::string& markdown,
                  const std::string& author, const std::string& title)
{
#ifndef __HAIKU__
	(void)projectRoot; (void)markdown; (void)author; (void)title;
	return {};
#else
	const std::string dir = Dir(projectRoot);
	if (dir.empty() || markdown.empty()) return {};
	paths::MkdirP(dir);
	EnsureIndexes(projectRoot);

	const std::string label = title.empty() ? TitleOf(markdown) : title;

	// Filename: timestamp plus a slug, like the board's. The timestamp
	// leads so the directory sorts chronologically when read by hand.
	const time_t now = std::time(nullptr);
	char stamp[32];
	std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
	std::string slug;
	for (unsigned char c : label) {
		if (std::isalnum(c)) slug += static_cast<char>(std::tolower(c));
		else if (!slug.empty() && slug.back() != '-') slug += '-';
		if (slug.size() >= 40) break;
	}
	while (!slug.empty() && slug.back() == '-') slug.pop_back();
	std::string path = dir + "/" + stamp + (slug.empty() ? "" : "-" + slug) + ".md";
	for (int i = 2; BEntry(path.c_str()).Exists() && i < 100; ++i)
		path = dir + "/" + stamp + "-" + slug + "-" + std::to_string(i) + ".md";

	{
		std::ofstream out(path, std::ios::trunc);
		if (!out) return {};
		out << markdown;
		if (markdown.back() != '\n') out << "\n";
	}

	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return {};
	WriteStr (node, kAttrTitle,    label);
	WriteStr (node, kAttrFrom,     author);
	WriteTime(node, kAttrCreated,  now);
	WriteTime(node, kAttrModified, now);
	BNodeInfo(&node).SetType(kMime);
	return path;
#endif
}


std::vector<Report> List(const std::string& projectRoot)
{
	std::vector<Report> out;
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
		if (path.size() < 3 || path.compare(path.size() - 3, 3, ".md") != 0)
			continue;
		Report r;
		if (Read(path, r)) out.push_back(std::move(r));
	}
	std::sort(out.begin(), out.end(), [](const Report& a, const Report& b) {
		return a.created > b.created;
	});
#endif
	return out;
}


bool Read(const std::string& path, Report& out)
{
#ifndef __HAIKU__
	(void)path; (void)out;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	out.path     = path;
	out.body     = Slurp(path);
	out.author   = ReadStr(node, kAttrFrom);
	out.created  = ReadTime(node, kAttrCreated);
	out.modified = ReadTime(node, kAttrModified);
	out.read     = ReadFlag(node, kAttrRead);

	// A report written by hand — dropped into the directory by the user,
	// or committed by someone else — has no attributes at all. Deriving
	// the title from the body and the time from the file keeps those
	// files first-class rather than showing a row of blanks.
	out.title = ReadStr(node, kAttrTitle);
	if (out.title.empty()) out.title = TitleOf(out.body);
	if (out.created == 0) {
		time_t c = 0;
		if (node.GetCreationTime(&c) == B_OK) out.created = c;
	}
	if (out.modified == 0) {
		time_t m = 0;
		if (node.GetModificationTime(&m) == B_OK) out.modified = m;
	}
	return true;
#endif
}


bool SetRead(const std::string& path, bool read)
{
#ifndef __HAIKU__
	(void)path; (void)read;
	return false;
#else
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return false;
	WriteFlag(node, kAttrRead, read);
	return true;
#endif
}


bool Delete(const std::string& path)
{
	if (path.empty()) return false;
	return std::remove(path.c_str()) == 0;
}


time_t LastBy(const std::string& projectRoot, const std::string& author)
{
	time_t latest = 0;
	for (const Report& r : List(projectRoot)) {
		// An empty author asks "when was the last report at all", which
		// is the right answer for a lone role and a safe one otherwise.
		if (!author.empty() && r.author != author) continue;
		if (r.created > latest) latest = r.created;
	}
	return latest;
}


void EnsureIndexes(const std::string& projectRoot)
{
#ifdef __HAIKU__
	// The volume that holds the reports, not the boot volume: a project
	// on a second disk would otherwise index the wrong device and every
	// query against the real one would silently match nothing.
	const std::string dir = Dir(projectRoot);
	if (dir.empty()) return;

	BEntry entry(dir.c_str());
	if (!entry.Exists()) entry.SetTo(projectRoot.c_str());
	if (!entry.Exists()) return;

	entry_ref ref;
	if (entry.GetRef(&ref) != B_OK) return;

	BVolume vol(ref.device);
	if (vol.InitCheck() != B_OK || !vol.KnowsQuery()) return;

	fs_create_index(vol.Device(), kAttrFrom,  B_STRING_TYPE, 0);
	fs_create_index(vol.Device(), kAttrTitle, B_STRING_TYPE, 0);
	// Already-present indexes return EEXIST, the normal case, ignored.
#else
	(void)projectRoot;
#endif
}

} // namespace reports
