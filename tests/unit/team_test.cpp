// Unit tests for team:: — <project>/.claude/team, the only source of a
// project's team (user directive 2026-09-29, "only use project settings
// folder"). The failure these guard: a project with no team file must have
// an EMPTY team, never a fallback to the global session store.
//
// Build: see the `test-unit` target in the top-level Makefile.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/paths.h"
#include "../../src/team.h"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::string MakeProject(const char* leaf)
{
	std::string dir = std::string("/tmp/team_test_") + std::to_string(getpid())
	                + "_" + leaf;
	mkdir(dir.c_str(), 0755);
	return dir;
}

std::string Slurp(const std::string& path)
{
	std::ifstream in(path);
	std::ostringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

}  // namespace

TEST_CASE("parse: fields, comments, blanks, trimming")
{
	const auto m = team::Parse(
		"# header\n"
		"\n"
		"  Signe Lind | tech-lead | 20260921-193307-signe-lind \n"
		"Liv Sundin|senior-developer|\n"
		"Nobody Yet\n"
		" | developer | orphan-without-name\n");
	REQUIRE(m.size() == 3);
	CHECK(m[0].name == "Signe Lind");
	CHECK(m[0].role == "tech-lead");
	CHECK(m[0].session == "20260921-193307-signe-lind");
	CHECK(m[1].session.empty());
	CHECK(m[2].name == "Nobody Yet");
	CHECK(m[2].role.empty());
}

TEST_CASE("no team file, or no project: the team is empty (no fallback)")
{
	CHECK(team::Load(MakeProject("empty")).empty());
	CHECK(team::Load("").empty());
	CHECK(team::Path("").empty());
}

TEST_CASE("path: trailing slash spelling is the same file")
{
	CHECK(team::Path("/x/Webpositive2") == "/x/Webpositive2/.claude/team");
	CHECK(team::Path("/x/Webpositive2/") == "/x/Webpositive2/.claude/team");
}

TEST_CASE("session path resolution")
{
	const std::string dir = paths::SessionsDir();
	CHECK(team::SessionPath({ "a", "r", "20260921-x" }) == dir + "/20260921-x.session");
	CHECK(team::SessionPath({ "a", "r", "20260921-x.session" }) == dir + "/20260921-x.session");
	CHECK(team::SessionPath({ "a", "r", "/abs/y.session" }) == "/abs/y.session");
	CHECK(team::SessionPath({ "a", "r", "" }).empty());
}

TEST_CASE("append creates .claude/team with a header; edits keep other lines")
{
	const std::string p = MakeProject("edit");
	REQUIRE(team::Append(p, { "Alva Nyström", "senior-developer", "s-alva" }));
	REQUIRE(team::Append(p, { "Johan Nordin", "developer", "s-johan" }));
	auto m = team::Load(p);
	REQUIRE(m.size() == 2);

	const std::string alva = team::SessionPath(m[0]);
	REQUIRE(team::SetName(p, alva, "Alva N"));
	REQUIRE(team::SetRole(p, alva, "architect"));
	CHECK_FALSE(team::SetName(p, "/nope.session", "x"));

	m = team::Load(p);
	REQUIRE(m.size() == 2);
	CHECK(m[0].name == "Alva N");
	CHECK(m[0].role == "architect");
	CHECK(m[1].name == "Johan Nordin");
	CHECK(team::FindBySession(m, alva) == &m[0]);
	CHECK(team::FindBySession(m, "") == nullptr);
	CHECK(Slurp(team::Path(p)).rfind("# Team:", 0) == 0);   // header kept
}

TEST_CASE("match: name beats role beats title; case-insensitive; no duplicates")
{
	const auto m = team::Parse(
		"Anna Berg   | developer | s-anna\n"
		"Developer   | designer  | s-dev-person\n"
		"Johan Nordin| developer | s-johan\n"
		"Signe Lind  | tech-lead | s-signe\n");
	auto titleOf = [](const std::string& role) {
		return role == "tech-lead" ? std::string("Tech Lead") : role;
	};

	// A person literally called "Developer" comes first; then everyone in
	// the developer role, in file order, so Ask can pick a free one.
	const auto dev = team::Match(m, "  DEVELOPER ", titleOf);
	REQUIRE(dev.size() == 3);
	CHECK(dev[0] == 1);
	CHECK(dev[1] == 0);
	CHECK(dev[2] == 2);

	const auto lead = team::Match(m, "tech lead", titleOf);
	REQUIRE(lead.size() == 1);
	CHECK(m[lead[0]].name == "Signe Lind");

	const auto byName = team::Match(m, "johan nordin", titleOf);
	REQUIRE(byName.size() == 1);
	CHECK(byName[0] == 2);

	CHECK(team::Match(m, "nobody", titleOf).empty());
	CHECK(team::Match(m, "   ", titleOf).empty());
	CHECK(team::Match(m, "tech lead", nullptr).empty());   // no titles known
}

TEST_CASE("remove drops exactly one member and keeps comments")
{
	const std::string p = MakeProject("remove");
	REQUIRE(team::Append(p, { "Alva", "developer", "s-alva" }));
	REQUIRE(team::Append(p, { "Johan", "developer", "s-johan" }));
	auto m = team::Load(p);
	REQUIRE(m.size() == 2);

	REQUIRE(team::Remove(p, team::SessionPath(m[0])));
	CHECK_FALSE(team::Remove(p, team::SessionPath(m[0])));   // already gone
	CHECK_FALSE(team::Remove(p, ""));

	m = team::Load(p);
	REQUIRE(m.size() == 1);
	CHECK(m[0].name == "Johan");
	CHECK(Slurp(team::Path(p)).rfind("# Team:", 0) == 0);
}

TEST_CASE("a separator or line break in a name cannot corrupt the file")
{
	const std::string p = MakeProject("clean");
	// '|' would shift the role into the session column; '\n' would split
	// one person into two lines.
	REQUIRE(team::Append(p, { "Ann | Evil", "developer", "s-ann" }));
	REQUIRE(team::Append(p, { "Bo\nGhost | x | y", "devops", "s-bo" }));
	auto m = team::Load(p);
	REQUIRE(m.size() == 2);
	CHECK(m[0].name == "Ann / Evil");
	CHECK(m[0].role == "developer");
	CHECK(m[0].session == "s-ann");
	CHECK(m[1].name == "Bo Ghost / x / y");
	CHECK(m[1].role == "devops");

	// Renames go through the same writer.
	REQUIRE(team::SetName(p, team::SessionPath(m[0]), "Ann\r\n|Lind"));
	m = team::Load(p);
	REQUIRE(m.size() == 2);
	CHECK(m[0].name == "Ann  /Lind");
	CHECK(m[0].session == "s-ann");
}

TEST_CASE("a name that is empty once cleaned is refused, not written")
{
	const std::string p = MakeProject("emptyname");
	CHECK_FALSE(team::Append(p, { " \n\t ", "developer", "s-x" }));
	REQUIRE(team::Append(p, { "Cleo", "developer", "s-cleo" }));
	auto m = team::Load(p);
	REQUIRE(m.size() == 1);
	// Renaming to nothing would make the line unparseable and Cleo vanish.
	CHECK_FALSE(team::SetName(p, team::SessionPath(m[0]), "  \r\n"));
	m = team::Load(p);
	REQUIRE(m.size() == 1);
	CHECK(m[0].name == "Cleo");
}
