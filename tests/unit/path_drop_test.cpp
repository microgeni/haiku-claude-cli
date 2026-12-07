#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <set>
#include <string>
#include <vector>

#include "../../src/path_drop.h"

namespace {

// A fake filesystem, so these tests assert the splitting logic rather
// than whatever happens to exist on the build machine.
const std::set<std::string> kFiles = {
	"/boot/home/a.png",
	"/boot/home/b.png",
	"/boot/home/My File.txt",
	"/boot/home/src/main.cpp",
	"/etc/passwd",
};

bool Fake(const std::string& p) { return kFiles.count(p) != 0; }

struct Split {
	bool                     ok = false;
	std::vector<std::string> paths;
	std::string              remainder;
};

Split Run(const std::string& line)
{
	Split s;
	s.ok = path_drop::SplitLeadingPaths(line, s.paths, s.remainder, Fake);
	return s;
}

} // namespace

TEST_CASE("a single dropped path with no text is a pure drop")
{
	const auto s = Run("/boot/home/a.png");
	REQUIRE(s.ok);
	CHECK(s.paths == std::vector<std::string>{ "/boot/home/a.png" });
	CHECK(s.remainder.empty());
}

TEST_CASE("several dropped paths are all collected")
{
	const auto s = Run("/boot/home/a.png /boot/home/b.png");
	REQUIRE(s.ok);
	CHECK(s.paths.size() == 2);
	CHECK(s.remainder.empty());
}

TEST_CASE("a path followed by a question keeps the question")
{
	const auto s = Run("/boot/home/src/main.cpp why does this fail?");
	REQUIRE(s.ok);
	CHECK(s.paths == std::vector<std::string>{ "/boot/home/src/main.cpp" });
	CHECK(s.remainder == "why does this fail?");
}

TEST_CASE("a path containing spaces resolves, because boundaries go longest-first")
{
	const auto s = Run("/boot/home/My File.txt summarise it");
	REQUIRE(s.ok);
	CHECK(s.paths == std::vector<std::string>{ "/boot/home/My File.txt" });
	CHECK(s.remainder == "summarise it");
}

TEST_CASE("a quoted path ends at its closing quote")
{
	const auto s = Run("\"/boot/home/My File.txt\" and then what");
	REQUIRE(s.ok);
	CHECK(s.paths == std::vector<std::string>{ "/boot/home/My File.txt" });
	CHECK(s.remainder == "and then what");
}

TEST_CASE("two paths and a trailing question")
{
	const auto s = Run("/boot/home/a.png /boot/home/b.png spot the difference");
	REQUIRE(s.ok);
	CHECK(s.paths.size() == 2);
	CHECK(s.remainder == "spot the difference");
}

// The gate matters more than the matching: this runs on every line the
// user submits, and a false positive silently eats part of a prompt.
TEST_CASE("ordinary prompts are not treated as drops")
{
	const char* prompts[] = {
		"explain this code",
		"what is in /boot/home/a.png",   // path not at the start
		"why does a/b fail",
		"",
		"   ",
		"../relative/path.txt and text", // not absolute
	};
	for (const char* p : prompts)
		CHECK_MESSAGE(!Run(p).ok, "wrongly treated as a drop: " << p);
}

TEST_CASE("slash commands are never mistaken for paths")
{
	// They pass the "starts with /" gate, so the file test is the only
	// thing standing between a slash command and being eaten as an
	// attachment.
	const char* commands[] = {
		"/help", "/compact", "/model sonnet", "/stats", "/exit",
	};
	for (const char* c : commands)
		CHECK_MESSAGE(!Run(c).ok, "slash command taken as a drop: " << c);
}

TEST_CASE("a directory-looking prefix that is not a regular file is left alone")
{
	// "/etc" is not in the fake set; only "/etc/passwd" is.
	CHECK_FALSE(Run("/etc is mounted read-only").ok);
	// The real file still works.
	const auto s = Run("/etc/passwd who can read this");
	REQUIRE(s.ok);
	CHECK(s.remainder == "who can read this");
}

TEST_CASE("an unterminated quote does not run off the end")
{
	CHECK_FALSE(Run("\"/boot/home/My File.txt").ok);
}

TEST_CASE("out-parameters are untouched when nothing matches")
{
	std::vector<std::string> paths{ "sentinel" };
	std::string              remainder = "sentinel";
	CHECK_FALSE(path_drop::SplitLeadingPaths("explain this", paths,
	                                         remainder, Fake));
	CHECK(paths == std::vector<std::string>{ "sentinel" });
	CHECK(remainder == "sentinel");
}
