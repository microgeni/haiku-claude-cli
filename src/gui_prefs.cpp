#include "gui_prefs.h"

#include <algorithm>

#include <File.h>

#include "paths.h"

namespace guiprefs {

namespace {

// The field holding each window's record.
constexpr const char* kWindow = "window";

// Recently-opened project roots, most recent first.
constexpr const char* kRecent = "recent_project";

// A legacy flat file is recognised by any of the keys that used to live at
// the top level. Checking several rather than one means a file written by
// a version that happened to omit, say, the frame is still recognised.
bool LooksLikeLegacyRecord(const BMessage& file)
{
	BRect       frame;
	const char* str = nullptr;
	float       f   = 0.0f;
	bool        b   = false;
	return file.FindRect("frame", &frame) == B_OK
	    || file.FindString("project_dir", &str) == B_OK
	    || file.FindString("open_tab", 0, &str) == B_OK
	    || file.FindString("model", &str) == B_OK
	    || file.FindFloat("zoom", &f) == B_OK
	    || file.FindBool("always_show_tabs", &b) == B_OK;
}

} // namespace


BMessage LoadFile()
{
	BMessage file;
	BFile f(paths::GuiPrefsPath().c_str(), B_READ_ONLY);
	if (f.InitCheck() != B_OK) return file;
	if (file.Unflatten(&f) != B_OK) return BMessage();
	return file;
}


bool WriteFile(const BMessage& file)
{
	paths::MkdirP(paths::ConfigDir());
	BFile f(paths::GuiPrefsPath().c_str(),
	        B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (f.InitCheck() != B_OK) return false;
	return file.Flatten(&f) == B_OK;
}


int32 WindowCount(const BMessage& file)
{
	type_code type  = B_ANY_TYPE;
	int32     count = 0;
	if (file.GetInfo(kWindow, &type, &count) == B_OK && count > 0)
		return count;

	// No records: either a legacy flat file (one window) or nothing.
	return LooksLikeLegacyRecord(file) ? 1 : 0;
}


bool WindowAt(const BMessage& file, int32 index, BMessage& out)
{
	if (index < 0) return false;

	if (file.FindMessage(kWindow, index, &out) == B_OK)
		return true;

	// Legacy: the single record is the file itself. Only index 0 exists.
	if (index == 0 && LooksLikeLegacyRecord(file)) {
		out = file;
		return true;
	}
	return false;
}


void AddWindow(BMessage& file, const BMessage& record)
{
	file.AddMessage(kWindow, &record);
}


void CarryForwardAppKeys(const BMessage& oldFile, BMessage& newFile)
{
	// Only the recent-projects list so far. Anything app-level added
	// later must be listed here too, or it will be silently dropped by
	// the next save — the file is always rewritten from scratch.
	const char* path = nullptr;
	for (int32 i = 0; oldFile.FindString(kRecent, i, &path) == B_OK; ++i) {
		if (path != nullptr && path[0] != '\0')
			newFile.AddString(kRecent, path);
	}
}


std::vector<std::string> RecentProjects(const BMessage& file)
{
	std::vector<std::string> out;
	const char* path = nullptr;
	for (int32 i = 0; file.FindString(kRecent, i, &path) == B_OK; ++i) {
		if (path != nullptr && path[0] != '\0')
			out.emplace_back(path);
	}
	return out;
}


void NoteRecentProject(const std::string& path)
{
	if (path.empty()) return;

	BMessage file = LoadFile();
	std::vector<std::string> recent = RecentProjects(file);

	// Move-to-front, so the list is a genuine MRU rather than a log of
	// every project ever opened.
	recent.erase(std::remove(recent.begin(), recent.end(), path),
	             recent.end());
	recent.insert(recent.begin(), path);
	if (recent.size() > kMaxRecentProjects) recent.resize(kMaxRecentProjects);

	file.RemoveName(kRecent);
	for (const std::string& p : recent) file.AddString(kRecent, p.c_str());
	WriteFile(file);
}

} // namespace guiprefs
