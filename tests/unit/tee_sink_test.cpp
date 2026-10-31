// TeeSink unit test.
//
// Guards the two properties that make a locally-typed turn visible on
// both the terminal and the phone while remote control is active. Both
// failed silently before — nothing crashed, output just went missing —
// so they are worth asserting rather than eyeballing.
//
//   1. Every event reaches BOTH children AS ITSELF. OutputSink gives
//      OnThinking/OnNotice/OnToolBegin/OnToolRow default bodies that
//      forward to OnMeta(). If TeeSink inherits any of those defaults,
//      the forwarding happens at the tee and both children get a
//      flattened meta line instead of their own override — which is how
//      the GUI lost extended thinking and showed legacy "[tool: X]"
//      text in place of structured rows.
//
//   2. AsTerminalSink() answers for a wrapped TerminalSink. api.cpp
//      reaches the spinner and the trailing-line Flush() through it; a
//      tee that returned null lost both, which is why handing
//      SendWithTools a bare TelegramSink printed nothing locally.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>
#include <vector>

#include "tee_sink.h"
#include "terminal_sink.h"

namespace {

// Records which event method was invoked, not just the text, so a
// default-body fallthrough to OnMeta() is detectable.
struct RecordingSink : OutputSink {
	std::vector<std::string> calls;

	void OnText(const std::string& chunk) override {
		calls.push_back("text:" + chunk);
	}
	void OnThinking(const std::string& chunk) override {
		calls.push_back("thinking:" + chunk);
	}
	void OnMeta(const std::string& text) override {
		calls.push_back("meta:" + text);
	}
	void OnNotice(const std::string& text) override {
		calls.push_back("notice:" + text);
	}
	void OnDiag(const std::string& text) override {
		calls.push_back("diag:" + text);
	}
	void OnError(const std::string& text) override {
		calls.push_back("error:" + text);
	}
	void OnToolStatus(const std::string& phase) override {
		calls.push_back("status:" + phase);
	}
	void OnToolBegin(const std::string& name,
	                 const std::string& detail) override {
		calls.push_back("begin:" + name + ":" + detail);
	}
	void OnToolRow(const ToolRow& row) override {
		calls.push_back("row:" + row.name);
	}

	api::Permission AskPermission(const std::string& tool_name,
	                              const nlohmann::json&,
	                              std::string*) override {
		calls.push_back("ask:" + tool_name);
		return api::Permission::Allow;
	}
};

// A sink that claims a terminal downstream. The sentinel is only ever
// compared, never dereferenced, so no TerminalSink need be constructed
// (which would drag tui.cpp and a real tty into the link).
TerminalSink* const kSentinel = reinterpret_cast<TerminalSink*>(0x1234);

struct TerminalishSink : RecordingSink {
	TerminalSink* AsTerminalSink() override { return kSentinel; }
};

} // namespace

TEST_CASE("every event reaches both children as itself")
{
	RecordingSink primary;
	RecordingSink secondary;
	TeeSink tee(&primary, &secondary);

	tee.OnText("hello");
	tee.OnThinking("pondering");
	tee.OnMeta("m");
	tee.OnNotice("n");
	tee.OnDiag("d");
	tee.OnError("e");
	tee.OnToolStatus("running");
	tee.OnToolBegin("Read", "file.cpp");

	OutputSink::ToolRow row;
	row.name = "Grep";
	tee.OnToolRow(row);

	const std::vector<std::string> expected = {
		"text:hello", "thinking:pondering", "meta:m", "notice:n",
		"diag:d", "error:e", "status:running",
		"begin:Read:file.cpp", "row:Grep",
	};

	CHECK(primary.calls == expected);
	CHECK(secondary.calls == expected);
}

TEST_CASE("defaulted events are not flattened into OnMeta")
{
	RecordingSink primary;
	RecordingSink secondary;
	TeeSink tee(&primary, &secondary);

	tee.OnThinking("x");
	OutputSink::ToolRow row;
	row.name = "Read";
	tee.OnToolRow(row);
	tee.OnToolBegin("Write", "f");
	tee.OnNotice("advisory");

	// If TeeSink inherited any OutputSink default body, these would
	// arrive as "meta:..." on both children instead.
	for (const RecordingSink* s : {&primary, &secondary}) {
		for (const std::string& c : s->calls)
			CHECK(c.rfind("meta:", 0) != 0);
	}
}

TEST_CASE("permission goes to the primary sink only")
{
	RecordingSink primary;
	RecordingSink secondary;
	TeeSink tee(&primary, &secondary);

	const nlohmann::json input = nlohmann::json::object();
	CHECK(tee.AskPermission("Bash", input, nullptr) == api::Permission::Allow);

	// Whoever is typing owns the decision: exactly one prompt, at the
	// primary. Two would race on the phone's inline keyboard.
	CHECK(primary.calls == std::vector<std::string>{"ask:Bash"});
	CHECK(secondary.calls.empty());
}

TEST_CASE("AsTerminalSink finds a terminal in either position")
{
	SUBCASE("neither child has one")
	{
		RecordingSink a, b;
		TeeSink tee(&a, &b);
		CHECK(tee.AsTerminalSink() == nullptr);
	}

	SUBCASE("primary is the terminal — the CLI's arrangement")
	{
		TerminalishSink term;
		RecordingSink telegram;
		TeeSink tee(&term, &telegram);
		CHECK(tee.AsTerminalSink() == kSentinel);
	}

	SUBCASE("secondary is the terminal")
	{
		RecordingSink gui;
		TerminalishSink term;
		TeeSink tee(&gui, &term);
		CHECK(tee.AsTerminalSink() == kSentinel);
	}
}

TEST_CASE("a null child is tolerated")
{
	RecordingSink only;

	TeeSink primaryOnly(&only, nullptr);
	primaryOnly.OnText("a");
	CHECK(only.calls == std::vector<std::string>{"text:a"});

	TeeSink secondaryOnly(nullptr, &only);
	secondaryOnly.OnText("b");
	CHECK(only.calls.size() == 2);

	// With no primary, permission falls through to the secondary rather
	// than silently denying.
	const nlohmann::json input = nlohmann::json::object();
	CHECK(secondaryOnly.AskPermission("Edit", input, nullptr)
	    == api::Permission::Allow);

	TeeSink empty(nullptr, nullptr);
	CHECK(empty.AskPermission("Edit", input, nullptr) == api::Permission::Deny);
	CHECK(empty.AsTerminalSink() == nullptr);
}
