// What a Task / StartTask sub-agent is told it is (subagent.h, "What a
// sub-agent inherits").
//
// The fault this pins down: in the GUI a turn's system prompt opens with
// the CALLER's identity and persona, and sub-agents were built on top of
// it — so every sub-agent a scrum master started was told it was the
// scrum master, after (or, with no subagent_type, instead of) its own
// role. Links the real subagent.cpp via the CLI object set.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <algorithm>
#include <string>

#include "agents.h"
#include "subagent.h"

namespace {

const std::string kCallerTurnSystem =
	"Your name is Olof Blom. You are the Scrum Master on this project's "
	"team. Answer as yourself.\n\nYou run the sprint.\n\n# Project memory";
const std::string kRoleFreeBase = "# Project memory";

agents::Agent Developer()
{
	agents::Agent a;
	a.name   = "developer";
	a.prompt = "You are a software developer.";
	return a;
}

bool Has(const std::string& text, const std::string& what)
{
	return text.find(what) != std::string::npos;
}

}  // namespace


TEST_CASE("with nothing installed (the CLI) the turn's prompt is inherited as before")
{
	const agents::Agent dev = Developer();
	CHECK(subagent::SubAgentSystem(nullptr, "base") == "base");
	CHECK(subagent::SubAgentSystem(&dev, "base")
	      == "You are a software developer.\n\nbase");
	CHECK(subagent::SubAgentSystem(&dev, "") == "You are a software developer.");
}

TEST_CASE("a sub-agent does not inherit the caller's identity or persona")
{
	subagent::ScopedInheritedSystem inherit([] { return kRoleFreeBase; });
	const agents::Agent dev = Developer();

	const std::string asDeveloper = subagent::SubAgentSystem(&dev, kCallerTurnSystem);
	CHECK(Has(asDeveloper, "You are a software developer."));
	CHECK(Has(asDeveloper, "# Project memory"));   // memory still applies
	CHECK_FALSE(Has(asDeveloper, "Scrum Master"));
	CHECK_FALSE(Has(asDeveloper, "Olof"));

	// No subagent_type: a generic sub-agent — not the caller again.
	const std::string generic = subagent::SubAgentSystem(nullptr, kCallerTurnSystem);
	CHECK(generic == kRoleFreeBase);
}

TEST_CASE("the base is composed only when a sub-agent is started")
{
	int calls = 0;
	subagent::ScopedInheritedSystem inherit([&calls] { ++calls; return kRoleFreeBase; });
	CHECK(calls == 0);
	subagent::SubAgentSystem(nullptr, kCallerTurnSystem);
	CHECK(calls == 1);
}

TEST_CASE("a colleague's turn inside the asker's installs its own base, then restores")
{
	// GUI Ask runs the colleague's turn on the ASKER's thread, nested.
	subagent::ScopedInheritedSystem asker([] { return std::string("asker base"); });
	{
		subagent::ScopedInheritedSystem colleague(
			[] { return std::string("colleague base"); });
		CHECK(subagent::InheritedSystem("x") == "colleague base");
	}
	CHECK(subagent::InheritedSystem("x") == "asker base");
}

TEST_CASE("a role granted StartTask can also collect its results")
{
	// A role file listed StartTask but not TaskStatus (2026-09-29): the
	// scrum master could start sub-tasks and never read them back.
	agents::Agent lead;
	lead.tools = "Ask, Read, startTask";
	const auto list = agents::ToolAllowList(lead);
	CHECK(std::find(list.begin(), list.end(), "TaskStatus") != list.end());

	agents::Agent both;
	both.tools = "StartTask, TaskStatus";
	CHECK(agents::ToolAllowList(both).size() == 2);   // not added twice

	agents::Agent none;
	none.tools = "Read";
	CHECK(agents::ToolAllowList(none).size() == 1);
}
