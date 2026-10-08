// The tech lead speaks by default.
//
// The failure this guards: _ApplyInputPolicy trusts Agent::acceptsInput,
// which only an `input: true` frontmatter line used to set — so every
// team whose tech-lead.md forgot the line (the WebPositive2 team, the
// shipped template before 2026-10-09) produced a tech lead the user
// could not type at. The doorway role must not depend on one optional
// line; an explicit `input: false` must still win; and nobody else may
// inherit the exception.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <cstdio>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../../src/agents.h"

namespace {

class TempRoles {
public:
	TempRoles()
	{
		fDir = "/tmp/claude-agents-test-" + std::to_string(getpid());
		mkdir(fDir.c_str(), 0755);
	}
	~TempRoles()
	{
		for (const std::string& f : fFiles) unlink(f.c_str());
		rmdir(fDir.c_str());
	}
	void Put(const std::string& leaf, const std::string& body)
	{
		const std::string path = fDir + "/" + leaf;
		std::ofstream(path) << body;
		fFiles.push_back(path);
	}
	const std::string& Dir() const { return fDir; }

private:
	std::string fDir;
	std::vector<std::string> fFiles;
};

const agents::Agent* Find(const agents::RegistryPtr& reg, const char* name)
{
	return reg ? reg->Find(name) : nullptr;
}

} // namespace


TEST_CASE("a tech-lead with no input: line accepts input anyway")
{
	TempRoles roles;
	roles.Put("tech-lead.md",
		"---\nname: tech-lead\ntitle: Tech lead\n---\nYou lead.\n");
	roles.Put("developer.md",
		"---\nname: developer\n---\nYou build.\n");

	const auto reg = agents::Load(roles.Dir(), "");
	const agents::Agent* lead = Find(reg, "tech-lead");
	REQUIRE(lead != nullptr);
	CHECK(lead->acceptsInput);

	// Nobody else inherits the doorway exception.
	const agents::Agent* dev = Find(reg, "developer");
	REQUIRE(dev != nullptr);
	CHECK_FALSE(dev->acceptsInput);
}


TEST_CASE("an explicit input: false still mutes a tech lead")
{
	TempRoles roles;
	roles.Put("tech-lead.md",
		"---\nname: tech-lead\ninput: false\n---\nSilent type.\n");
	const auto reg = agents::Load(roles.Dir(), "");
	const agents::Agent* lead = Find(reg, "tech-lead");
	REQUIRE(lead != nullptr);
	CHECK_FALSE(lead->acceptsInput);
}


TEST_CASE("input: true still works for any role, as before")
{
	TempRoles roles;
	roles.Put("scrum-master.md",
		"---\nname: scrum-master\ninput: true\n---\nYou run the board.\n");
	const auto reg = agents::Load(roles.Dir(), "");
	const agents::Agent* sm = Find(reg, "scrum-master");
	REQUIRE(sm != nullptr);
	CHECK(sm->acceptsInput);
}
