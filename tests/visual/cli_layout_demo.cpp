// cli_layout_demo — print a representative transcript using the real
// cli_layout grammar, so the glyph rows, rules and spacing can be
// eyeballed in a real terminal without spending an API call.
//
// Links src/cli_layout.cpp and nothing else: the module is deliberately
// free of any dependency on the terminal layer, which is what makes
// this harness (and unit testing) possible.
//
//   make layout-demo && ./build/layout-demo
//
// The glyph table at the end is the alignment check. Every tool glyph
// is a 4-byte emoji from one Unicode block, so the terminal gives them
// all the same advance and the trailing "|" bars line up whether that
// advance is one column or two. A ragged bar means a glyph slipped in
// from outside that block — run `make glyph-probe` to measure.

#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#include "../../src/cli_layout.h"

namespace {

void Heading(const std::string& title)
{
	std::cout << "\n\x1b[7m " << title << " \x1b[0m\n";
}

} // namespace

int main()
{
	cli_layout::SetColorEnabled(true);
	cli_layout::SetLayout(cli_layout::Layout::Modern);
	cli_layout::BeginTurn();

	Heading("a full turn");

	// The user's message block.
	std::cout << "\n" << cli_layout::Separator(true) << "\n"
	          << cli_layout::UserEcho("add a --version flag and test it") << "\n"
	          << cli_layout::ClosingSeparator(true) << "\n";

	// A reasoning block: dim bar, dim text, the thought line, dim bar.
	std::cout << cli_layout::TakeGap() << "\n"
	          << cli_layout::Separator(false) << "\n"
	          << cli_layout::ReasoningLine("**Planning the change**") << "\n"
	          << cli_layout::ReasoningLine("The flag belongs in main.cpp next to") << "\n"
	          << cli_layout::ReasoningLine("the existing argument parsing.") << "\n"
	          << cli_layout::ThoughtLine(3.0,
	                 "**Planning the change** The flag belongs in main.cpp.") << "\n"
	          << cli_layout::ClosingSeparator(false) << "\n";

	// Tool rows, including a failure and a diff hanging in the gutter.
	struct Row { const char* name; const char* detail; double secs; bool ok; const char* note; };
	const std::vector<Row> rows = {
		{ "Read",  "src/main.cpp",            0.2,  true,  ""       },
		{ "Grep",  "\"--version\" src/",      0.05, true,  ""       },
		{ "Edit",  "src/main.cpp",            0.3,  true,  ""       },
		{ "Bash",  "make && ./build/claude --version", 4.1, true, "" },
		{ "Bash",  "pytest -q",               0.4,  false, "exit 1" },
	};
	for (const auto& r : rows) {
		cli_layout::NoteTool(r.name, r.ok);
		std::cout << cli_layout::TakeGap()
		          << cli_layout::ToolRow(r.name, r.detail, r.secs, r.ok, r.note) << "\n";
		if (std::string(r.name) == "Edit") {
			std::cout << cli_layout::GutterLine("\x1b[1msrc/main.cpp\x1b[0m") << "\n"
			          << cli_layout::GutterLine("\x1b[32m+\tif (arg == \"--version\") {\x1b[0m") << "\n"
			          << cli_layout::GutterLine("\x1b[32m+\t\tPrintVersion();\x1b[0m") << "\n"
			          << cli_layout::GutterLine("") << "\n";
		}
	}

	// The answer, then the turn footer.
	std::cout << cli_layout::TakeGap() << cli_layout::AnswerLabel() << "\n"
	          << "Added the flag and confirmed it reports 1.16.0.\n"
	          << cli_layout::TurnFooter(12.4) << "\n";

	Heading("tool glyphs (bars should all line up)");
	std::cout << "\n";
	const std::vector<const char*> tools = {
		"Read", "Write", "Edit", "Bash", "ReadOnlyShell", "Glob", "Grep",
		"Query", "WebFetch", "WebSearch", "Task", "StartTask", "TaskStatus",
		"Skill", "TodoRead", "TodoWrite", "ReadAttr", "WriteAttr",
		"IndexAttr", "Ask", "Assign", "Report", "WriteSkill", "Unknown",
	};
	for (const char* t : tools) {
		// Every glyph cell has the same width, so padding the name to a
		// fixed length is enough to make the bars form a column.
		std::string row = cli_layout::ToolRow(t, "", 0.0, true, "");
		const int pad = 24 - static_cast<int>(std::string(t).size());
		std::cout << row << std::string(pad > 0 ? pad : 1, ' ') << "|\n";
	}
	// A failed row swaps in the failure glyph; it must keep the column.
	std::cout << cli_layout::ToolRow("Bash", "", 0.0, false, "")
	          << std::string(24 - 4, ' ') << "|\n";

	Heading("status row at several widths");
	cli_layout::StatusInfo st;
	st.model         = "claude-sonnet-4-5-20250929";
	st.turnCount     = 7;
	st.sessionInput  = 48000;
	st.sessionOutput = 3400;
	st.contextTokens = 68000;
	st.contextWindow = 200000;
	st.cwd           = "~/Code/Projects/haiku-claude-cli";
	st.gitBranch     = "dev";
	std::cout << "\n";
	for (const int w : { 100, 80, 60, 40 }) {
		std::printf("%3d |", w);
		std::cout << cli_layout::StatusRow(st, w) << "|\n";
	}
	std::cout << "\nbusy, and with a mode badge:\n\n";
	st.busy     = true;
	st.activity = "running tests";
	st.elapsed  = 14.0;
	st.badges   = "\x1b[32m\xE2\x96\xA3 PLAN\x1b[0m";
	for (const int w : { 100, 80, 60 }) {
		std::printf("%3d |", w);
		std::cout << cli_layout::StatusRow(st, w) << "|\n";
	}
	std::cout << "\ncontext pressure (gauge turns amber at 65%, red at 85%):\n\n";
	st.busy = false; st.activity.clear(); st.badges.clear();
	for (const int pct : { 10, 50, 70, 90 }) {
		st.contextTokens = st.contextWindow * pct / 100;
		std::printf("%3d%% |", pct);
		std::cout << cli_layout::StatusRow(st, 80) << "|\n";
	}

	Heading("classic layout (unchanged legacy output)");
	cli_layout::SetLayout(cli_layout::Layout::Classic);
	std::cout << "\nIsModern() = " << (cli_layout::IsModern() ? "true" : "false")
	          << "  — session.cpp and terminal_sink.cpp fall back to the\n"
	             "  \"[tool: X -> N bytes]\" meta lines in this mode.\n\n";
	return 0;
}
