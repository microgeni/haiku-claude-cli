// Unit tests for paths::SameProject — the one predicate the team roster,
// the project tree, the board and Ask/Assign use to decide whether a
// session belongs to a project. Regression for 2026-09-29: the same
// project was on disk as "/x/Webpositive2" and "/x/Webpositive2/", the
// exact-string compare kept one half, and the roster showed the wrong team.
//
// Build: see the `test-unit` target in the top-level Makefile.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/paths.h"

#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using paths::SameProject;

TEST_CASE("trailing slash does not split a project (dir need not exist)") {
	CHECK(SameProject("/no/such/Proj", "/no/such/Proj/"));
	CHECK(SameProject("/no/such/Proj//", "/no/such/Proj"));
	CHECK_FALSE(SameProject("/no/such/Proj", "/no/such/Proj2"));
	CHECK_FALSE(SameProject("/no/such/Proj", "/no/such/proj"));
}

TEST_CASE("empty is not a wildcard") {
	CHECK_FALSE(SameProject("", "/no/such/Proj"));
	CHECK_FALSE(SameProject("/no/such/Proj", ""));
	CHECK_FALSE(SameProject("", ""));
}

TEST_CASE("existing directory: symlink, dot segments and slashes resolve") {
	char tmpl[] = "/tmp/sameproj.XXXXXX";
	const char* dir = mkdtemp(tmpl);
	REQUIRE(dir != nullptr);
	const std::string real = std::string(dir) + "/real";
	const std::string link = std::string(dir) + "/link";
	REQUIRE(mkdir(real.c_str(), 0755) == 0);
	REQUIRE(symlink(real.c_str(), link.c_str()) == 0);

	CHECK(SameProject(real, real + "/"));
	CHECK(SameProject(real, link));
	CHECK(SameProject(real, link + "/"));
	CHECK(SameProject(real, std::string(dir) + "/./real"));
	CHECK(SameProject(real, std::string(dir) + "//real"));
	CHECK_FALSE(SameProject(real, std::string(dir)));

	unlink(link.c_str());
	rmdir(real.c_str());
	rmdir(dir);
}

TEST_CASE("CLAUDE_CONFIG_DIR replaces the whole profile") {
	const char* saved = std::getenv("CLAUDE_CONFIG_DIR");
	const std::string keep = saved ? saved : "";

	unsetenv("CLAUDE_CONFIG_DIR");
	const std::string normal = paths::ConfigDir();
	CHECK(normal.find("claude-cli") != std::string::npos);

	setenv("CLAUDE_CONFIG_DIR", "/tmp/claude-dev-profile//", 1);
	CHECK(paths::ConfigDir() == "/tmp/claude-dev-profile");
	// Everything derived from it moves too — the point is that a dev build
	// cannot touch the installed app's prefs or sessions.
	CHECK(paths::GuiPrefsPath() == "/tmp/claude-dev-profile/gui_prefs.msg");
	CHECK(paths::SessionsDir() == "/tmp/claude-dev-profile/sessions");

	// Empty means unset, not "the current directory".
	setenv("CLAUDE_CONFIG_DIR", "", 1);
	CHECK(paths::ConfigDir() == normal);

	if (saved) setenv("CLAUDE_CONFIG_DIR", keep.c_str(), 1);
	else unsetenv("CLAUDE_CONFIG_DIR");
}
