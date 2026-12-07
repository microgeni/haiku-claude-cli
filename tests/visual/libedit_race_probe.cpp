// libedit_race_probe — does streamed output from a worker thread
// disturb a line being edited by libedit?
//
// This is the question that decides whether the async-turn refactor is
// viable. It has already defeated one implementation: commit e502699
// removed the LocalWorker thread because of "multiline edit glitches
// that stemmed from the flush timer and cout interceptor racing with
// libedit while the user typed". See docs/ASYNC_TURN_PLAN.md.
//
// The current design differs in two ways that may or may not be
// enough: writes go out immediately rather than being re-emitted by a
// flush timer, and they are serialised by tui::OutputLock. This probe
// exists to test exactly that, under the real machinery — the real
// DECSTBM frame, the real repl::ReadMessage(), the real OutputLock.
//
//   make race-probe
//   ./build/race-probe              # writes serialised by OutputLock
//   ./build/race-probe --no-lock    # the lock removed, as a control
//   ./build/race-probe --quiet      # no streaming, as a baseline
//
// Type the target sentence, using a trailing backslash to continue
// onto a second line — the multi-line path is what broke last time,
// because it drives tui::ExpandInputArea(). The probe then reports
// whether what libedit handed back matches what you were asked to
// type, so the result is objective rather than a matter of impression.
//
// Watch for the subjective half too: cursor jumping, characters
// appearing in the wrong column, the prompt being overwritten,
// backspace erasing the wrong cell. That is what "edit glitches"
// looked like.

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>

#include "../../src/repl.h"
#include "../../src/tui.h"

namespace {

// Two lines, joined with a backslash continuation, so the editor is
// forced through the multi-line expansion path.
const char* kTargetLine1 = "the quick brown fox jumps over the lazy dog \\";
const char* kTargetLine2 = "and then keeps running until it reaches the end";

std::string Expected()
{
	std::string first = kTargetLine1;
	first.pop_back();                   // the trailing backslash
	return first + "\n" + kTargetLine2;
}

// Plausible streamed output: varying widths, some long enough to wrap,
// so the probe exercises the same scrolling a real reply would.
const char* kChatter[] = {
	"Reading src/session.cpp to find the turn loop.",
	"The REPL is synchronous: run_turn() blocks the main thread, so libedit",
	"only owns stdin between turns.",
	"  main.cpp:99  tui::Init()",
	"Checking whether the status bar is safe to write from another thread...",
	"No mutex. SetStatusBar() writes straight to the fd.",
	"short",
	"That means an interleaved write can split an escape sequence down the",
	"middle, which corrupts the display rather than merely reordering text.",
};
constexpr int kChatterLines = sizeof(kChatter) / sizeof(kChatter[0]);

} // namespace

int main(int argc, char** argv)
{
	bool useLock = true;
	bool quiet   = false;
	for (int i = 1; i < argc; ++i) {
		if (std::strcmp(argv[i], "--no-lock") == 0) useLock = false;
		else if (std::strcmp(argv[i], "--quiet") == 0) quiet = true;
	}

	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
		std::cerr << "race-probe needs a real terminal.\n";
		return 2;
	}

	tui::Init();
	repl::Init("/tmp/claude-race-probe-history");

	tui::InstallStatusBar(std::string(" race probe \xE2\x80\x94 ")
		+ (quiet ? "baseline, no streaming"
		         : (useLock ? "streaming WITH OutputLock"
		                    : "streaming WITHOUT OutputLock")));

	std::cout << "\n"
	          << "Type this, with the backslash, pressing Enter at the end of\n"
	          << "each line. The second line continues the first.\n\n"
	          << "  " << kTargetLine1 << "\n"
	          << "  " << kTargetLine2 << "\n\n"
	          << "Edit as you go \xE2\x80\x94 use backspace and the arrow keys, so the\n"
	          << "redraw path is exercised, not just insertion.\n\n"
	          << std::flush;

	std::atomic<bool> stop{false};
	std::thread       worker;
	if (!quiet) {
		worker = std::thread([&stop, useLock]() {
			int i = 0;
			while (!stop.load()) {
				const char* text = kChatter[i++ % kChatterLines];
				if (useLock) {
					// The real streaming path: serialised, and the
					// cursor put back where the chat region expects it.
					const tui::OutputLock lock;
					tui::PositionCursorForChat();
					std::cout << text << "\n" << std::flush;
				} else {
					// The control: identical writes, no serialisation.
					tui::PositionCursorForChat();
					std::cout << text << "\n" << std::flush;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(70));
			}
		});
	}

	std::string got;
	tui::PositionCursorForInput();
	const bool ok = repl::ReadMessage(tui::UserPrompt(),
	                                  tui::ContinuationPrompt(), got);

	stop.store(true);
	if (worker.joinable()) worker.join();

	tui::TeardownStatusBar();
	repl::Deinit();

	// ── verdict ──────────────────────────────────────────────────────
	const std::string want = Expected();
	std::cout << "\n\n==== RESULT ====\n\n";
	if (!ok) {
		std::cout << "ReadMessage() returned false (EOF). No comparison.\n";
		return 1;
	}

	std::cout << "mode:     " << (quiet ? "baseline"
	                                    : (useLock ? "with OutputLock"
	                                               : "WITHOUT OutputLock")) << "\n";
	std::cout << "expected: [" << want << "]\n";
	std::cout << "received: [" << got  << "]\n";
	std::cout << "bytes:    expected " << want.size()
	          << ", received " << got.size() << "\n\n";

	if (got == want) {
		std::cout << "MATCH \xE2\x80\x94 libedit handed back exactly what was typed.\n"
		             "If the *display* also stayed correct while typing, this\n"
		             "mode is clean.\n";
		return 0;
	}
	std::cout << "MISMATCH \xE2\x80\x94 what libedit returned is not what was asked\n"
	             "for. Either a typo (rerun) or the race corrupted the buffer.\n"
	             "Rerun with --quiet: if that matches, the streaming is at\n"
	             "fault and not your typing.\n";
	return 1;
}
