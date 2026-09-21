// Role-scoped skills and the garbage lifecycle.
//
// Two behaviours that are easy to get subtly wrong and impossible to
// notice going wrong:
//
//   * Scoping decides what lands in every request's system prompt. Too
//     loose and roles are pointless; too tight and a shared skill
//     silently stops being offered to anyone.
//   * The garbage state is the first thing in this codebase that deletes
//     the user's files without being asked. The rule that makes that
//     defensible is that CollectGarbage() removes ONLY what is already
//     marked — never anything it decides for itself.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <cstdlib>
#include <ctime>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>

#include "skills.h"

namespace {

struct TempSkills {
	std::string root;

	TempSkills()
	{
		char tmpl[] = "/tmp/claude-skills-XXXXXX";
		const char* made = mkdtemp(tmpl);
		root = made ? made : "";
	}

	~TempSkills()
	{
		if (!root.empty())
			std::system(("rm -rf '" + root + "' 2>/dev/null").c_str());
	}

	// Write a skill, optionally owned by a role.
	void Write(const std::string& name, const std::string& description,
	           const std::string& role = std::string()) const
	{
		const std::string dir = root + "/" + name;
		mkdir(dir.c_str(), 0755);
		std::ofstream f(dir + "/SKILL.md");
		f << "---\n";
		f << "name: " << name << "\n";
		f << "description: " << description << "\n";
		if (!role.empty()) f << "role: " << role << "\n";
		f << "---\n\nDo the thing.\n";
	}

	// Age a skill by backdating its SKILL.md. A skill that has never
	// been invoked ages from file mtime, so without this every skill in
	// a test is seconds old and no threshold can ever fire — which is
	// how the first version of these tests passed while marking nothing.
	void Age(const std::string& name, int days) const
	{
		const std::string file = root + "/" + name + "/SKILL.md";
		struct timeval tv[2];
		tv[0].tv_sec = tv[1].tv_sec = ::time(nullptr)
		                            - static_cast<time_t>(days) * 86400;
		tv[0].tv_usec = tv[1].tv_usec = 0;
		utimes(file.c_str(), tv);
	}

	bool Exists(const std::string& name) const
	{
		struct stat st {};
		return stat((root + "/" + name + "/SKILL.md").c_str(), &st) == 0;
	}

	void Load() const { skills::Load(root, std::string()); }
};

const skills::Skill* Find(const std::string& name)
{
	return skills::Find(name);
}

} // namespace


TEST_CASE("a skill with no role is shared with everyone")
{
	TempSkills t;
	REQUIRE_FALSE(t.root.empty());
	t.Write("shared-thing", "Everyone uses this.");
	t.Load();

	const skills::Skill* s = Find("shared-thing");
	REQUIRE(s != nullptr);
	CHECK(s->role.empty());

	// In scope for a named role and for no role at all.
	CHECK(skills::InScopeForRole(*s, "developer"));
	CHECK(skills::InScopeForRole(*s, ""));
}


TEST_CASE("a role's skill is scoped to that role")
{
	TempSkills t;
	REQUIRE_FALSE(t.root.empty());
	t.Write("ship-it", "Release procedure.", "developer");
	t.Load();

	const skills::Skill* s = Find("ship-it");
	REQUIRE(s != nullptr);
	CHECK(s->role == "developer");

	CHECK(skills::InScopeForRole(*s, "developer"));
	CHECK(skills::InScopeForRole(*s, "Developer"));   // case-insensitive
	CHECK_FALSE(skills::InScopeForRole(*s, "designer"));

	// Somebody with no role sees only shared skills; a named skill
	// belongs to somebody.
	CHECK_FALSE(skills::InScopeForRole(*s, ""));
}


TEST_CASE("the prompt index follows the installed role")
{
	TempSkills t;
	REQUIRE_FALSE(t.root.empty());
	t.Write("shared-thing", "Everyone uses this.");
	t.Write("ship-it",      "Release procedure.", "developer");
	t.Write("pick-colours", "Palette work.",      "designer");
	t.Load();

	SUBCASE("no role installed shows everything (the CLI's behaviour)")
	{
		const std::string block = skills::SystemBlock();
		CHECK(block.find("shared-thing") != std::string::npos);
		CHECK(block.find("ship-it")      != std::string::npos);
		CHECK(block.find("pick-colours") != std::string::npos);
	}

	SUBCASE("a role sees its own skills and the shared ones")
	{
		skills::ScopedRole scope("developer");
		const std::string block = skills::SystemBlock();
		CHECK(block.find("shared-thing") != std::string::npos);
		CHECK(block.find("ship-it")      != std::string::npos);
		CHECK(block.find("pick-colours") == std::string::npos);
	}

	SUBCASE("scope is restored when it goes out of scope")
	{
		{
			skills::ScopedRole scope("designer");
			CHECK(skills::SystemBlock().find("ship-it") == std::string::npos);
		}
		// Back to unscoped, so everything is visible again.
		CHECK(skills::SystemBlock().find("ship-it") != std::string::npos);
	}
}


TEST_CASE("CollectGarbage removes only what is already marked")
{
	// The safety property. Everything here is freshly written, so
	// nothing has aged into garbage and the sweep must take nothing —
	// even though every one of these skills is unused.
	TempSkills t;
	REQUIRE_FALSE(t.root.empty());
	t.Write("fresh-one", "Written just now.");
	t.Write("fresh-two", "Also written just now.");
	t.Load();

	const std::vector<std::string> removed = skills::CollectGarbage();
	CHECK(removed.empty());
	CHECK(t.Exists("fresh-one"));
	CHECK(t.Exists("fresh-two"));
}


TEST_CASE("a skill marked garbage survives the run that marked it")
{
	// The mark/sweep gap. Callers sweep BEFORE marking, so a skill that
	// ages into garbage during this run is still on disk afterwards and
	// only a later run removes it. That window is what makes automatic
	// deletion defensible: there is always a chance to use it (which
	// revives it) or to pin it.
	TempSkills t;
	REQUIRE_FALSE(t.root.empty());
	t.Write("doomed", "Nobody has run this in ages.");
	t.Age("doomed", 200);
	t.Load();

	// Sweep first — nothing is marked yet.
	CHECK(skills::CollectGarbage().empty());

	// Then mark. Assert the mark actually happened rather than trusting
	// it: if nothing is marked, everything below passes for the wrong
	// reason and the sweep is never exercised at all.
	REQUIRE(skills::ApplyLifecycle(30, 90, 180) == 1);
	const skills::Skill* marked = Find("doomed");
	REQUIRE(marked != nullptr);
	REQUIRE(marked->state == "garbage");

	// Still on disk: this run swept before it marked.
	CHECK(t.Exists("doomed"));

	// The NEXT run is the one that removes it.
	const std::vector<std::string> removed = skills::CollectGarbage();
	REQUIRE(removed.size() == 1);
	CHECK(removed[0] == "doomed");
	CHECK_FALSE(t.Exists("doomed"));

	// And the in-memory registry no longer claims it exists.
	CHECK(Find("doomed") == nullptr);
}


TEST_CASE("a pinned skill is never collected")
{
	TempSkills t;
	REQUIRE_FALSE(t.root.empty());
	t.Write("precious", "Rarely used, but mine.");
	t.Load();

	t.Age("precious", 500);          // far past every threshold
	skills::SetPinned("precious", true);
	skills::ApplyLifecycle(30, 90, 180);
	skills::CollectGarbage();

	// Pinning opts out of every automatic transition, so it never
	// reaches the state the sweep acts on.
	CHECK(t.Exists("precious"));
}


TEST_CASE("menu scoping matches prompt scoping")
{
	// Tools > Skills filters with InScopeForRole, the same predicate
	// SystemBlock() uses. If the two ever diverge the menu would offer a
	// person skills their prompt says they do not have, or hide ones it
	// says they do — and either way the disagreement is invisible until
	// somebody notices the menu lying.
	TempSkills t;
	REQUIRE_FALSE(t.root.empty());
	t.Write("shared-thing", "Everyone.");
	t.Write("ship-it",      "Release.", "developer");
	t.Write("pick-colours", "Palette.", "designer");
	t.Load();

	const std::string role = "developer";

	// What the menu would show.
	std::vector<std::string> menu;
	for (const auto& s : skills::All())
		if (skills::InScopeForRole(s, role)) menu.push_back(s.name);

	// What the prompt shows.
	std::string block;
	{
		skills::ScopedRole scope(role);
		block = skills::SystemBlock();
	}

	REQUIRE(menu.size() == 2);
	for (const std::string& name : menu)
		CHECK(block.find(name) != std::string::npos);

	// And the one left out of the menu is left out of the prompt too.
	CHECK(block.find("pick-colours") == std::string::npos);
}
