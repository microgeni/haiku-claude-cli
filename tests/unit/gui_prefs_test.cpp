// Unit tests for the GUI preferences file format (docs/TABS_PLAN.md §12.5).
//
// The file used to describe exactly one window, so with several open the
// last to quit overwrote the rest and a multi-project layout could never
// come back. It now holds a "window" array, and — the part most likely to
// break silently — still reads the old flat layout, because everyone
// upgrading has one.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <Message.h>
#include <Rect.h>

#include "gui_prefs.h"

namespace {

// A flat file in the pre-§12.5 shape.
BMessage LegacyFile()
{
	BMessage file('GPRF');
	file.AddRect("frame", BRect(10, 20, 810, 620));
	file.AddString("project_dir", "/Data/Code/one");
	file.AddString("model", "claude-sonnet-4-5");
	file.AddFloat("zoom", 1.25f);
	file.AddString("open_tab", "/sessions/a");
	file.AddString("open_tab", "/sessions/b");
	return file;
}

BMessage Record(const char* project, const BRect& frame)
{
	BMessage rec;
	rec.AddRect("frame", frame);
	rec.AddString("project_dir", project);
	return rec;
}

} // namespace


TEST_CASE("an empty file describes no windows")
{
	// Distinct from a legacy file: "nothing saved yet" must not be
	// mistaken for "one window with default everything", or a first run
	// would restore a phantom window.
	BMessage empty('GPRF');
	CHECK(guiprefs::WindowCount(empty) == 0);

	BMessage out;
	CHECK_FALSE(guiprefs::WindowAt(empty, 0, out));
}


TEST_CASE("a legacy flat file reads as exactly one window")
{
	const BMessage file = LegacyFile();
	CHECK(guiprefs::WindowCount(file) == 1);

	BMessage rec;
	REQUIRE(guiprefs::WindowAt(file, 0, rec));

	// The keys must be found in the same place, so every existing reader
	// works against the record unchanged.
	BRect frame;
	const char* project = nullptr;
	float zoom = 0.0f;
	CHECK(rec.FindRect("frame", &frame) == B_OK);
	CHECK(frame == BRect(10, 20, 810, 620));
	CHECK(rec.FindString("project_dir", &project) == B_OK);
	CHECK(std::string(project) == "/Data/Code/one");
	CHECK(rec.FindFloat("zoom", &zoom) == B_OK);
	CHECK(zoom == doctest::Approx(1.25f));

	// Including the repeated fields.
	const char* tab = nullptr;
	REQUIRE(rec.FindString("open_tab", 0, &tab) == B_OK);
	CHECK(std::string(tab) == "/sessions/a");
	REQUIRE(rec.FindString("open_tab", 1, &tab) == B_OK);
	CHECK(std::string(tab) == "/sessions/b");

	// And there is no second window to restore.
	BMessage second;
	CHECK_FALSE(guiprefs::WindowAt(file, 1, second));
}


TEST_CASE("several windows round-trip in order")
{
	BMessage file('GPRF');
	guiprefs::AddWindow(file, Record("/Data/Code/one",   BRect(0, 0, 800, 600)));
	guiprefs::AddWindow(file, Record("/Data/Code/two",   BRect(50, 50, 850, 650)));
	guiprefs::AddWindow(file, Record("/Data/Code/three", BRect(90, 90, 890, 690)));

	REQUIRE(guiprefs::WindowCount(file) == 3);

	// Order matters: it is the order windows are respawned in, so a
	// layout should come back arranged as it was left.
	const char* expected[] = { "/Data/Code/one", "/Data/Code/two",
	                           "/Data/Code/three" };
	for (int32 i = 0; i < 3; ++i) {
		BMessage rec;
		REQUIRE(guiprefs::WindowAt(file, i, rec));
		const char* project = nullptr;
		REQUIRE(rec.FindString("project_dir", &project) == B_OK);
		CHECK(std::string(project) == expected[i]);
	}

	BMessage past;
	CHECK_FALSE(guiprefs::WindowAt(file, 3, past));
}


TEST_CASE("new-format records win over stray top-level keys")
{
	// A file written by the new code that also happens to carry legacy
	// keys (an upgrade in progress, or a hand-edited file) must be read
	// as its records, not as one legacy window.
	BMessage file = LegacyFile();
	guiprefs::AddWindow(file, Record("/Data/Code/new-a", BRect(0, 0, 800, 600)));
	guiprefs::AddWindow(file, Record("/Data/Code/new-b", BRect(10, 10, 810, 610)));

	CHECK(guiprefs::WindowCount(file) == 2);

	BMessage rec;
	REQUIRE(guiprefs::WindowAt(file, 0, rec));
	const char* project = nullptr;
	REQUIRE(rec.FindString("project_dir", &project) == B_OK);
	CHECK(std::string(project) == "/Data/Code/new-a");
}


TEST_CASE("a negative index is rejected rather than wrapping")
{
	const BMessage file = LegacyFile();
	BMessage out;
	CHECK_FALSE(guiprefs::WindowAt(file, -1, out));
}


TEST_CASE("app-level keys survive a rebuild of the window records")
{
	// The file is rewritten from scratch on every save, so anything that
	// is not a window record has to be carried across explicitly. Without
	// that, opening a second window would wipe the recent-projects list —
	// a data-loss bug with no visible cause.
	BMessage oldFile('GPRF');
	oldFile.AddString("recent_project", "/Data/Code/one");
	oldFile.AddString("recent_project", "/Data/Code/two");
	guiprefs::AddWindow(oldFile, Record("/Data/Code/one", BRect(0, 0, 800, 600)));

	BMessage rebuilt('GPRF');
	guiprefs::CarryForwardAppKeys(oldFile, rebuilt);
	guiprefs::AddWindow(rebuilt, Record("/Data/Code/two", BRect(0, 0, 800, 600)));

	const std::vector<std::string> recent = guiprefs::RecentProjects(rebuilt);
	REQUIRE(recent.size() == 2);
	CHECK(recent[0] == "/Data/Code/one");
	CHECK(recent[1] == "/Data/Code/two");

	// And the new layout is what it says it is.
	CHECK(guiprefs::WindowCount(rebuilt) == 1);
}


TEST_CASE("a file holding only recents describes no windows")
{
	// WindowCount() must not mistake app-level keys for a legacy window
	// record, or a first run that has merely opened a project would
	// restore a phantom window.
	BMessage file('GPRF');
	file.AddString("recent_project", "/Data/Code/one");

	CHECK(guiprefs::WindowCount(file) == 0);
	BMessage out;
	CHECK_FALSE(guiprefs::WindowAt(file, 0, out));
}


TEST_CASE("recent projects read back in the order stored")
{
	BMessage file('GPRF');
	file.AddString("recent_project", "/first");
	file.AddString("recent_project", "/second");
	file.AddString("recent_project", "/third");

	const std::vector<std::string> recent = guiprefs::RecentProjects(file);
	REQUIRE(recent.size() == 3);
	CHECK(recent[0] == "/first");    // most recent first
	CHECK(recent[2] == "/third");
}
