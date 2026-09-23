// tools_context_test.cpp — the per-session tool sandbox (docs/TABS_PLAN.md §4).
//
// Before this, tool execution was anchored to the *process* working
// directory: relative paths resolved against wherever the app was launched,
// no matter what the session's working directory said. In the GUI (which
// never chdir()s) that meant the system prompt told Claude one directory
// while Write/Edit/Glob used another, and two tabs could never have
// different roots.
//
// These tests pin the contract: with a ScopedContext installed, relative
// paths resolve under that root, and forked tools (Bash) run there too.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <cstdlib>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "api.h"
#include "config.h"
#include "paths.h"
#include "tools.h"

namespace {

// A unique temporary directory to act as a session root.
std::string MakeTempRoot()
{
	char tmpl[] = "/tmp/claude_toolctx_XXXXXX";
	const char* dir = mkdtemp(tmpl);
	REQUIRE(dir != nullptr);
	return std::string(dir);
}

bool Exists(const std::string& path)
{
	struct stat st {};
	return stat(path.c_str(), &st) == 0;
}

std::string ReadAll(const std::string& path)
{
	std::ifstream f(path);
	return std::string((std::istreambuf_iterator<char>(f)),
	                    std::istreambuf_iterator<char>());
}

} // namespace


TEST_CASE("no context installed keeps the historical process-cwd behaviour")
{
	char buf[4096];
	REQUIRE(getcwd(buf, sizeof(buf)) != nullptr);
	CHECK(tools::RootDir() == std::string(buf));
	// A relative path is anchored to the cwd, which is where it would have
	// resolved anyway — so the CLI is unaffected by the change.
	CHECK(tools::ResolvePath("src/tools.cpp")
	      == std::string(buf) + "/src/tools.cpp");
	// Absolute paths are never rewritten.
	CHECK(tools::ResolvePath("/boot/home/x") == "/boot/home/x");
}


TEST_CASE("a scoped context redirects relative paths to the session root")
{
	const std::string root = MakeTempRoot();
	{
		tools::ScopedContext ctx({root});
		CHECK(tools::RootDir() == root);
		CHECK(tools::ResolvePath("notes.txt") == root + "/notes.txt");
		CHECK(tools::ResolvePath("a/b/c.txt") == root + "/a/b/c.txt");
	}
	// Restored on scope exit, so nested turns and sub-agents nest cleanly.
	CHECK(tools::RootDir() != root);
}


TEST_CASE("contexts nest and restore the previous root")
{
	const std::string outer = MakeTempRoot();
	const std::string inner = MakeTempRoot();
	tools::ScopedContext a({outer});
	CHECK(tools::RootDir() == outer);
	{
		tools::ScopedContext b({inner});
		CHECK(tools::RootDir() == inner);
	}
	CHECK(tools::RootDir() == outer);
}


TEST_CASE("Write with a relative path lands under the session root")
{
	const std::string root = MakeTempRoot();
	tools::ScopedContext ctx({root});

	tools::json in;
	in["path"]    = "sub/dir/hello.txt";
	in["content"] = "under the root\n";
	const tools::ToolResult r = tools::Run("Write", in);
	CHECK_FALSE(r.is_error);

	// It must be under the session root...
	CHECK(Exists(root + "/sub/dir/hello.txt"));
	CHECK(ReadAll(root + "/sub/dir/hello.txt") == "under the root\n");

	// ...and NOT under the process cwd, which is the bug this fixes.
	char buf[4096];
	REQUIRE(getcwd(buf, sizeof(buf)) != nullptr);
	CHECK_FALSE(Exists(std::string(buf) + "/sub/dir/hello.txt"));
}


TEST_CASE("Read resolves relative paths against the session root")
{
	const std::string root = MakeTempRoot();
	{
		std::ofstream f(root + "/readme.txt");
		f << "line one\nline two\n";
	}
	tools::ScopedContext ctx({root});

	tools::json in;
	in["path"] = "readme.txt";
	const tools::ToolResult r = tools::Run("Read", in);
	CHECK_FALSE(r.is_error);
	CHECK(r.content.find("line one") != std::string::npos);
}


TEST_CASE("Bash runs in the session root, not the process cwd")
{
	const std::string root = MakeTempRoot();
	tools::ScopedContext ctx({root});

	tools::json in;
	in["command"] = "pwd";
	const tools::ToolResult r = tools::Run("Bash", in);
	CHECK_FALSE(r.is_error);
	// mkdtemp may hand back a symlinked path (/tmp -> /boot/system/cache/tmp
	// on Haiku), so compare on the trailing component rather than the whole
	// string.
	const std::string leaf = root.substr(root.rfind('/'));
	CHECK(r.content.find(leaf) != std::string::npos);
}


TEST_CASE("Glob keeps relative results relative")
{
	const std::string root = MakeTempRoot();
	{
		std::ofstream a(root + "/one.cpp"); a << "x";
		std::ofstream b(root + "/two.cpp"); b << "y";
	}
	tools::ScopedContext ctx({root});

	tools::json in;
	in["pattern"] = "*.cpp";
	const tools::ToolResult r = tools::Run("Glob", in);
	CHECK_FALSE(r.is_error);
	// Matched under the root, but reported in the shape the caller asked in.
	CHECK(r.content.find("one.cpp") != std::string::npos);
	CHECK(r.content.find(root) == std::string::npos);
}


// ── Per-session todo list (docs/TABS_PLAN.md §4) ─────────────────────────────

TEST_CASE("each session's todo list is independent")
{
	std::vector<tools::Todo> tabA;
	std::vector<tools::Todo> tabB;

	tools::json writeA;
	writeA["todos"] = tools::json::array({
		{{"content", "tab A task"}, {"status", "pending"}}});
	tools::json writeB;
	writeB["todos"] = tools::json::array({
		{{"content", "tab B task"}, {"status", "in_progress"}}});

	{
		tools::ScopedContext ctx({"", &tabA});
		CHECK_FALSE(tools::Run("TodoWrite", writeA).is_error);
	}
	{
		tools::ScopedContext ctx({"", &tabB});
		CHECK_FALSE(tools::Run("TodoWrite", writeB).is_error);
	}

	// Neither overwrote the other — the whole point.
	REQUIRE(tabA.size() == 1);
	REQUIRE(tabB.size() == 1);
	CHECK(tabA[0].content == "tab A task");
	CHECK(tabB[0].content == "tab B task");

	// And TodoRead in one session sees only that session's list.
	{
		tools::ScopedContext ctx({"", &tabA});
		const tools::ToolResult r = tools::Run("TodoRead", tools::json::object());
		CHECK(r.content.find("tab A task") != std::string::npos);
		CHECK(r.content.find("tab B task") == std::string::npos);
	}
}


// ── Per-session plan mode (docs/TABS_PLAN.md §4) ─────────────────────────────

TEST_CASE("plan mode is per-session and filters the advertised tools")
{
	// Baseline: with plan mode off, a mutating tool is advertised.
	auto advertises = [](const char* name) {
		const tools::json defs = tools::Definitions();
		for (const auto& t : defs)
			if (t.value("name", std::string{}) == name) return true;
		return false;
	};

	{
		api::ScopedPlanMode off(false);
		CHECK(api::PlanModeActive() == false);
		CHECK(advertises("Write"));
		CHECK(advertises("Read"));
	}
	{
		api::ScopedPlanMode on(true);
		CHECK(api::PlanModeActive() == true);
		// Mutating tools are stripped; read-only ones survive.
		CHECK_FALSE(advertises("Write"));
		CHECK_FALSE(advertises("Bash"));
		CHECK(advertises("Read"));
	}
	// Nesting restores, so one session's plan mode cannot leak into another.
	{
		api::ScopedPlanMode outer(true);
		{
			api::ScopedPlanMode inner(false);
			CHECK(api::PlanModeActive() == false);
		}
		CHECK(api::PlanModeActive() == true);
	}
}


// ── Role allow-list vs. WriteSkill ───────────────────────────────────────────
// A role's `tools:` list must not hide WriteSkill: recording your own
// procedure is not touching the work, and the hook does the role scoping.

TEST_CASE("WriteSkill survives a role allow-list that does not name it")
{
	int hookCalls = 0;
	tools::SetSkillHook([&](const std::string&, const std::string&,
	                        const std::string&, bool) -> tools::ToolResult {
		++hookCalls;
		return {"saved", false};
	});

	auto advertises = [](const char* name) {
		for (const auto& t : tools::Definitions())
			if (t.value("name", std::string{}) == name) return true;
		return false;
	};

	{
		// A tech-lead-shaped list: read-only tools, no Write, no WriteSkill.
		tools::ScopedContext ctx({"", nullptr, {"Read", "Grep"}});
		CHECK(tools::ToolAllowed("WriteSkill"));
		CHECK_FALSE(tools::ToolAllowed("Write"));
		CHECK(advertises("WriteSkill"));
		CHECK_FALSE(advertises("Write"));

		tools::json in;
		in["name"]        = "my-procedure";
		in["description"] = "When to do the thing";
		in["body"]        = "1. Do it.";
		const tools::ToolResult r = tools::Run("WriteSkill", in);
		CHECK_FALSE(r.is_error);
		CHECK(hookCalls == 1);

		// The exemption is WriteSkill only — Write is still refused.
		tools::json w;
		w["path"]    = "x.txt";
		w["content"] = "x";
		CHECK(tools::Run("Write", w).is_error);
	}

	tools::SetSkillHook(nullptr);
}


// ── Working-directory precedence (config::ResolveWorkingDir) ─────────────────
// The session's own directory outranks the app-wide project directory, which
// outranks the process cwd. Expressed in exactly one place so the system
// prompt and the tool sandbox can never disagree.

TEST_CASE("an explicit session directory wins over the project directory")
{
	CHECK(config::ResolveWorkingDir("/work/session", "/work/project")
	      == "/work/session");
}

TEST_CASE("a session with no directory of its own inherits the project dir")
{
	CHECK(config::ResolveWorkingDir("", "/work/project") == "/work/project");
}

TEST_CASE("with neither set the caller falls back to the process cwd")
{
	// Empty is the "unset" marker all the way down: tools::RootDir() turns
	// it into getcwd(), which is what the CLI wants.
	CHECK(config::ResolveWorkingDir("", "").empty());
}

TEST_CASE("whitespace-only paths count as unset, not as a directory")
{
	CHECK(config::ResolveWorkingDir("   ", "/work/project") == "/work/project");
	CHECK(config::ResolveWorkingDir("  ", "  ").empty());
	// Surrounding whitespace is trimmed rather than passed to the sandbox.
	CHECK(config::ResolveWorkingDir(" /work/session ", "") == "/work/session");
}

TEST_CASE("the resolved directory is what the sandbox actually uses")
{
	// The end-to-end contract: whatever ResolveWorkingDir returns is what
	// tools anchor to. This is the pairing that must never drift apart.
	const std::string resolved = config::ResolveWorkingDir("", "/work/project");
	tools::ScopedContext ctx({resolved});
	CHECK(tools::RootDir() == "/work/project");
	CHECK(tools::ResolvePath("src/main.cpp") == "/work/project/src/main.cpp");
}


// ── Project memory follows the session, not the process cwd (§4.1) ──────────

TEST_CASE("project CLAUDE.md resolves against the session's directory")
{
	// The CLI form is unchanged: cwd-relative, because it chdir()s.
	CHECK(paths::ProjectMemoryPath() == "CLAUDE.md");
	CHECK(paths::ProjectMemoryPath("") == "CLAUDE.md");

	// The GUI form follows whichever project the tab is on.
	CHECK(paths::ProjectMemoryPath("/work/alpha") == "/work/alpha/CLAUDE.md");
	CHECK(paths::ProjectMemoryPath("/work/beta")  == "/work/beta/CLAUDE.md");
	// A trailing slash must not produce a doubled separator.
	CHECK(paths::ProjectMemoryPath("/work/alpha/") == "/work/alpha/CLAUDE.md");
}

TEST_CASE("two projects get two different memory files")
{
	// The property that matters: tabs on different projects must not be
	// handed the same CLAUDE.md.
	const std::string a = config::ResolveWorkingDir("", "/work/alpha");
	const std::string b = config::ResolveWorkingDir("/work/beta", "/work/alpha");
	CHECK(paths::ProjectMemoryPath(a) != paths::ProjectMemoryPath(b));
	CHECK(paths::ProjectMemoryPath(b) == "/work/beta/CLAUDE.md");
}
