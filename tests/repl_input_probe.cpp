// repl_input_probe — drives the real repl input layer for
// tests/repl_input_test.sh. Linked against build/repl.o and its pure
// dependencies; the terminal-frame calls are stubbed so the probe needs
// neither tui.o nor a status frame.
//
//   repl_input_probe <mode> <result-file>
//
// Modes:
//   type        read one message and write it out
//   restore     RestoreInput() a line, then read
//   restore-ml  RestoreInput() two lines, then read
//   pending     sit with the tty in its ordinary (canonical) mode for a
//               moment, then report what TakePendingInput() returns
//
// The result file gets the message as hex bytes, so the shell side can
// compare exactly and a stray control byte is visible.

#include <cstdio>
#include <cstring>
#include <string>
#include <termios.h>
#include <unistd.h>

#include "paths.h"
#include "repl.h"
#include "tui.h"

namespace tui {
void ExpandInputArea(const std::string&) {}
void CollapseInputArea() {}
void SuspendScrollRegion() {}
void RestoreScrollRegion() {}
void PositionCursorForInput() {}
std::string Meta(const std::string& text) { return text; }
} // namespace tui

namespace paths {
bool EnsureParentDir(const std::string&) { return true; }
} // namespace paths

namespace {

void WriteHex(FILE* out, const char* label, const std::string& bytes)
{
	std::fprintf(out, "%s=", label);
	for (const char c : bytes)
		std::fprintf(out, "%02x", static_cast<unsigned char>(c));
	std::fprintf(out, "\n");
}

} // namespace

int main(int argc, char** argv)
{
	if (argc < 3) return 2;
	const std::string mode = argv[1];
	FILE* out = std::fopen(argv[2], "w");
	if (out == nullptr) return 2;

	repl::Init("");

	if (mode == "pending") {
		struct termios before {};
		tcgetattr(STDIN_FILENO, &before);
		// Tell the driver the tty is ready, then leave it alone the way
		// the REPL does between a turn's reader stopping and libedit
		// starting.
		std::printf("READY\n");
		std::fflush(stdout);
		usleep(1200 * 1000);
		const std::string pending = repl::TakePendingInput();
		struct termios after {};
		tcgetattr(STDIN_FILENO, &after);
		WriteHex(out, "pending", pending);
		std::fprintf(out, "mode_restored=%d\n",
			before.c_lflag == after.c_lflag
			&& before.c_cc[VMIN] == after.c_cc[VMIN]
			&& before.c_cc[VTIME] == after.c_cc[VTIME] ? 1 : 0);
		// Nothing may be left behind for libedit to read twice.
		WriteHex(out, "second", repl::TakePendingInput());
	} else {
		if (mode == "restore")
			repl::RestoreInput("restored \xC3\xA9 text");
		else if (mode == "restore-ml")
			repl::RestoreInput("line one\nline two");

		std::string line;
		const bool ok = repl::ReadMessage("> ", "... ", line);
		std::fprintf(out, "ok=%d\n", ok ? 1 : 0);
		WriteHex(out, "line", line);
	}

	std::fclose(out);
	repl::Deinit();
	return 0;
}
