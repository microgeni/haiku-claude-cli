// Harness for tests/mirror_render_test.sh.
//
// Reproduces the byte sequence telegram.cpp ProcessUpdate() writes to the
// local terminal around a remote turn, so the test can emulate a screen and
// assert the mirrored reply is actually VISIBLE rather than merely emitted.
//
// Modes:
//   nopark — render at wherever the turn left the cursor (the old bug).
//   park   — re-park at the chat scroll-region bottom first (the fix).
//
// Must run on a PTY: tui gates its whole fixed-frame path on isatty(stdout).

#include "tui.h"

#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>

// Stub so tui.o links without dragging in libedit.
namespace repl { int RealTtyFd() { return STDOUT_FILENO; } }

int
main(int argc, char** argv)
{
	const bool park = (argc > 1 && std::strcmp(argv[1], "park") == 0);

	tui::Init();
	tui::InstallStatusBar("probe status");

	// ── ProcessUpdate() preamble: save cursor, clear input row, park ──
	std::cout << "\x1b""7";
	tui::ClearInputRow();
	tui::PositionCursorForChat();
	const std::string prompt = tui::UserPrompt();

	std::cout << tui::Meta("[remote probe] a question") << "\n";

	// ── Stand-in for api::SendWithTools ──
	// Its Esc guard takes the cursor over (SetGuardOwnsCursor), paints the
	// draft on the input row (N-2) and emits bare newlines, so the cursor
	// no longer sits in the chat scroll region when the turn returns.
	std::cout << "\x1b[38;1H";
	std::cout << "\n";

	// ── The history appender, on the Telegram worker thread ──
	std::thread worker([park]{
		const std::string reply =
			"**MIRRORMARK** bold and plain text.\n"
			"\n"
			"- item one\n"
			"- item two\n"
			"\n"
			"Trailing `code` line.\n";
		const tui::OutputLock lock;
		if (park) tui::PositionCursorForChat();
		tui::MarkdownRenderer renderer;
		renderer.Write(reply);
		renderer.Flush();
		std::cout << "\n" << std::flush;
	});
	worker.join();

	// ── CursorGuard destructor ──
	tui::RepaintInputRow(prompt);
	std::cout << "\x1b""8" << std::flush;

	tui::TeardownStatusBar();
	return 0;
}
