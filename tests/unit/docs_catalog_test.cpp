// The docs catalog: the project's markdown, in reading order.
//
// The order IS the feature — ROADMAP first was the user's explicit call
// (it is the document the Docs view exists for), then README, then the
// history and the handbook, then everything else. A regression here
// would not crash anything; it would just quietly open the wrong
// document first, forever.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <cstdio>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../../src/docs_catalog.h"

namespace {

class TempProject {
public:
	TempProject()
	{
		fRoot = "/tmp/claude-docs-test-" + std::to_string(getpid());
		mkdir(fRoot.c_str(), 0755);
		mkdir((fRoot + "/docs").c_str(), 0755);
	}
	~TempProject()
	{
		for (const std::string& f : fFiles) unlink(f.c_str());
		rmdir((fRoot + "/docs").c_str());
		rmdir(fRoot.c_str());
	}
	void Put(const std::string& leaf, const std::string& body)
	{
		const std::string path = fRoot + "/" + leaf;
		std::ofstream(path) << body;
		fFiles.push_back(path);
	}
	const std::string& Root() const { return fRoot; }

private:
	std::string fRoot;
	std::vector<std::string> fFiles;
};

} // namespace


TEST_CASE("reading order: ROADMAP, README, CHANGELOG, CLAUDE, rest, docs/")
{
	TempProject p;
	p.Put("zebra.md",        "# Zebra notes\n");
	p.Put("docs/alpha.md",   "# Alpha\n");
	p.Put("CLAUDE.md",       "# Handbook\n");
	p.Put("CHANGELOG.md",    "# Changelog\n");
	p.Put("README.md",       "# The Project\n");
	p.Put("docs/ROADMAP.md", "# Roadmap\n");
	p.Put("notes.txt",       "not markdown\n");

	const auto cat = docs::Catalog(p.Root());
	REQUIRE(cat.size() == 6);
	CHECK(cat[0].leaf == "docs/ROADMAP.md");   // first wherever it lives
	CHECK(cat[1].leaf == "README.md");
	CHECK(cat[2].leaf == "CHANGELOG.md");
	CHECK(cat[3].leaf == "CLAUDE.md");
	CHECK(cat[4].leaf == "zebra.md");          // remaining root, alpha
	CHECK(cat[5].leaf == "docs/alpha.md");     // docs/ last, alpha
}


TEST_CASE("titles come from the first heading, the leaf stands in")
{
	TempProject p;
	p.Put("README.md",  "intro line\n\n# The Real Title  \nbody\n");
	p.Put("ROADMAP.md", "no heading here at all\n");

	const auto cat = docs::Catalog(p.Root());
	REQUIRE(cat.size() == 2);
	CHECK(cat[0].leaf  == "ROADMAP.md");
	CHECK(cat[0].title == "ROADMAP.md");       // fallback: the leaf
	CHECK(cat[1].title == "The Real Title");   // trimmed
}


TEST_CASE("a heading inside a leading code fence is not a title")
{
	TempProject p;
	p.Put("README.md", "```\n# not a title\n```\n# Actual\n");
	const auto cat = docs::Catalog(p.Root());
	REQUIRE(cat.size() == 1);
	CHECK(cat[0].title == "Actual");
}


TEST_CASE("an empty or absent project is an empty catalog, not an error")
{
	CHECK(docs::Catalog("").empty());
	CHECK(docs::Catalog("/nonexistent/nowhere").empty());
	TempProject p;
	CHECK(docs::Catalog(p.Root()).empty());
}
