#ifndef HAIKU_CLAUDE_CLI_GUI_PREFS_H
#define HAIKU_CLAUDE_CLI_GUI_PREFS_H

#include <string>
#include <vector>

#include <Message.h>

// The GUI preferences file: a flattened BMessage at paths::GuiPrefsPath().
//
// It used to describe exactly one window — one "frame", one "project_dir",
// one "open_tab" list — which was correct while the GUI had one window and
// wrong from the moment a window became a project (docs/TABS_PLAN.md
// §12.5). With several windows open, whichever quit last overwrote the
// others, so a multi-project layout could never come back.
//
// The file now holds a "window" array of sub-messages, one per window,
// each carrying the keys that used to sit at the top level. The old flat
// layout is still read: a file with no "window" entries is presented as a
// single record, so an existing prefs file restores exactly as before and
// is rewritten in the new shape on the next save.
namespace guiprefs {

// Read the preferences file. Returns an empty message when it is missing
// or unreadable, which callers treat as "no preferences yet".
BMessage LoadFile();

// Write it back, creating the settings directory if needed.
bool WriteFile(const BMessage& file);

// How many window records the file describes.
//
// Returns 1 for a legacy flat file that has any recognisable content, and
// 0 for an empty or absent one — so "no records" genuinely means "nothing
// to restore" rather than "old format".
int32 WindowCount(const BMessage& file);

// The record at `index`, or false if there is none. For a legacy flat
// file, index 0 yields the file itself: the keys are in the same place,
// so every reader works unchanged.
bool WindowAt(const BMessage& file, int32 index, BMessage& out);

// Add a window record to a file being built.
void AddWindow(BMessage& file, const BMessage& record);

// ── Application-level keys ─────────────────────────────────────────────
// Keys that belong to the app rather than to any one window. They live at
// the top level alongside the "window" array, which is free for them now
// that per-window state has moved into records.

// Copy the app-level keys from an existing file into one being rebuilt.
// Saving writes the file wholesale, so without this every save would
// discard them.
void CarryForwardAppKeys(const BMessage& oldFile, BMessage& newFile);

// The recently-opened project roots, most recent first.
std::vector<std::string> RecentProjects(const BMessage& file);

// Record `path` as the most recent project: moved to the front if already
// present, trimmed to a fixed maximum. Reads, updates and rewrites the
// preferences file, so it is safe to call without holding one.
void NoteRecentProject(const std::string& path);

// How many recent projects are kept.
constexpr size_t kMaxRecentProjects = 10;

} // namespace guiprefs

#endif // HAIKU_CLAUDE_CLI_GUI_PREFS_H
