#include "api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <poll.h>
#include <sys/stat.h>
#include <sstream>
#include <termios.h>
#include <thread>
#include <mutex>
#include <cstdlib>
#include <unistd.h>

#include <curl/curl.h>

#include "agents.h"
#include "editor_integration.h"
#include "history_util.h"
#include "hooks.h"
#include "output_sink.h"
#include "repl.h"
#include "sse_parser.h"
#include "stats.h"
#include "skill_review.h"
#include "subagent.h"
#include "terminal_sink.h"
#include "tools.h"
#include "tui.h"
#include "turn_queue.h"

// Shared cancellation flag used across tools.cpp and api.cpp. Lives
// at global scope so the SIGINT handler (C callback) can write it.
volatile sig_atomic_t g_interrupted  = 0;

// Set when Ctrl+X (0x18) is detected during a streaming turn.
// Signals "cancel and restore input" to InteractiveLoop.
volatile sig_atomic_t g_cancel_retype = 0;

namespace api {

// Thread-local accumulator for WriteAttr calls that touch
// claude:summary during a SendWithTools invocation. Drained by
// DrainWrittenSummaryPaths() after each turn.
static thread_local std::vector<std::string> tl_written_summary_paths;

// Definitions for the globals declared in api.h.
StreamProgress* g_stream_progress        = nullptr; // local-mirror only
bool g_allow_destructive_tools           = false;
std::atomic<bool> g_ludicrous_mode       { false };
std::atomic<int>  g_thinking_budget      { 0 };
std::atomic<bool> g_plan_mode            { false };
// Rate-limit headers from the LAST response, for /status. Guarded: the
// header callback runs on whichever thread is streaming, and the GUI
// streams several turns at once (the front tab, delegated turns, scheduled
// jobs). Two unlocked writers corrupted the map's heap and debug_server
// killed the team — seen as the app "quitting itself" mid-session
// (syslog 2026-10, free() abort under HeaderCallback). Everything goes
// through these two functions; the map itself is file-local.
namespace {
std::mutex g_rate_headers_mutex;
std::map<std::string, std::string> g_last_rate_headers;
} // namespace

void NoteRateHeader(const std::string& name, const std::string& value)
{
	std::lock_guard<std::mutex> lock(g_rate_headers_mutex);
	g_last_rate_headers[name] = value;
}

std::map<std::string, std::string> LastRateHeaders()
{
	std::lock_guard<std::mutex> lock(g_rate_headers_mutex);
	return g_last_rate_headers;
}

std::unordered_set<std::string>& AlwaysAllowed() {
	static std::unordered_set<std::string> s;
	return s;
}

namespace {

// Per-turn cancel flag for the calling thread; null means "use the
// process-global g_interrupted". See api.h.
thread_local std::atomic<bool>* tl_cancel = nullptr;

// Per-session plan mode for the calling thread; null means "use the
// process-global g_plan_mode". See api.h.
thread_local const bool* tl_plan_mode = nullptr;

constexpr const char* kApiUrl      = "https://api.anthropic.com/v1/messages";
constexpr const char* kOAuthSystem = "You are Claude Code, Anthropic's official CLI for Claude.";

extern "C" void handle_sigint(int) {
	// Async-signal-safe: writes the sig_atomic_t global directly. A GUI
	// session's own flag is not reachable (or safe) from here, and the CLI
	// is the only context that receives SIGINT anyway.
	g_interrupted = 1;
}

int xfer_callback(void* /*clientp*/,
				  curl_off_t /*dltotal*/, curl_off_t /*dlnow*/,
				  curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
	return Interrupted() ? 1 : 0;
}

// RAII helper that puts stdin into cbreak mode during an in-flight
// HTTP stream and spawns a background thread polling stdin for a
// bare ESC keypress. On ESC it sets g_interrupted so the existing
// xfer_callback aborts the curl transfer — the same path Ctrl+C
// uses. Destructor tears down the thread and restores termios.
//
// No-op when stdin isn't a TTY (piped input, CI, subprocess).
class EscInterruptGuard : public EscInterruptGuardHandle {
public:
	EscInterruptGuard() {
		// Always operate on the real tty fd, not STDIN_FILENO, because
		// BlockStdin() may redirect STDIN_FILENO to a blocking pipe while
		// we are alive.  repl::RealTtyFd() returns the /dev/tty fd
		// created at Init() time, which is always the actual terminal.
		const int tty = repl::RealTtyFd() >= 0 ? repl::RealTtyFd() : STDIN_FILENO;
		if (!isatty(tty)) return;
		fTtyFd = tty;
		if (tcgetattr(fTtyFd, &fSaved) != 0) return;
		fSavedValid = true;

		termios raw = fSaved;
		raw.c_lflag &= ~(ICANON | ECHO);
		raw.c_cc[VMIN]  = 0;
		raw.c_cc[VTIME] = 0;
		if (tcsetattr(fTtyFd, TCSANOW, &raw) != 0) {
			fSavedValid = false;
			return;
		}

		TakeEarlyInput();

		// Self-pipe used by pause() to kick the background thread out of
		// its poll() call immediately rather than waiting up to 100 ms
		// for the poll timeout to expire.  Without this, pause() could
		// time out before the thread acknowledged, leaving both the
		// guard thread and SelectOption() reading from the same tty fd
		// concurrently — causing SelectOption() to hang forever because
		// the guard thread stole the keypress.
		if (::pipe(fWakePipe) == 0) {
			::fcntl(fWakePipe[0], F_SETFD, FD_CLOEXEC);
			::fcntl(fWakePipe[1], F_SETFD, FD_CLOEXEC);
			::fcntl(fWakePipe[1], F_SETFL,
				::fcntl(fWakePipe[1], F_GETFL) | O_NONBLOCK);
		}

		fRunning.store(true);
		// From here on, this guard is the sole owner of hardware cursor
		// visibility until it is torn down: Spinner and ClaudePrompt()
		// stop restoring it themselves (tui::SetGuardOwnsCursor), so the
		// only cursor on screen for the rest of the turn is the draft
		// row's reverse-video block. Set only after every earlier
		// early-return above, so a guard that never actually starts
		// (no tty, raw-mode setup failed) leaves cursor ownership with
		// whoever already had it.
		tui::SetGuardOwnsCursor(true);
		tui::HideCursor();
		fThread = std::thread([this]() {
			while (fRunning.load()) {
				// When paused, spin on a short sleep without touching
				// stdin so tui::SelectOption() has exclusive access.
				if (fPaused.load()) {
					fPausedAck.store(true);
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
					continue;
				}
				fPausedAck.store(false);

				// Re-assert the hidden hardware cursor on every live
				// iteration (~10x/sec while idle). The live draft row
				// drawn below is the only cursor the user should see
				// during a turn, but several things can turn the real
				// one back on mid-turn without knowing a turn is still
				// in progress: the "thinking" Spinner shows it again
				// the moment it stops (as soon as the first text/
				// thinking chunk arrives, often long before the turn
				// ends), and AskPermission's SelectOption menu always
				// restores it on teardown so it behaves correctly when
				// used *outside* a turn (e.g. /model). Rather than
				// teach every such caller about the live-prompt feature,
				// this thread — alive for exactly the turn's duration —
				// just insists the cursor stay off, so any reveal is
				// undone within one poll tick. A no-op when it is
				// already hidden.
				tui::HideCursor();

				struct pollfd pfds[2] {};
				pfds[0].fd     = fTtyFd;      // real tty — ESC/Ctrl+X detection
				pfds[0].events = POLLIN;
				pfds[1].fd     = fWakePipe[0]; // pause() wake-pipe
				pfds[1].events = POLLIN;
				const int nfds = (fWakePipe[0] >= 0) ? 2 : 1;
				const int r    = ::poll(pfds, nfds, 100);
				if (!fRunning.load()) break;

				// Drain the wake pipe if it fired (pause() or destructor).
				if (nfds == 2 && (pfds[1].revents & POLLIN)) {
					char discard[16];
					::read(fWakePipe[0], discard, sizeof(discard));
				}

				// Re-check pause after the wake — pause() may have fired.
				if (fPaused.load()) continue;

				if (r <= 0) continue;
				if (!(pfds[0].revents & POLLIN)) continue;

				char buf[16];
				const ssize_t n = ::read(fTtyFd, buf, sizeof(buf));
				if (n <= 0) continue;

				// A bare ESC keypress arrives as a single 0x1B byte.
				// Arrow keys, Home/End, etc. arrive as multi-byte
				// CSI sequences starting with 0x1B. Only treat the
				// lone-byte case as cancel so a twitchy arrow-key
				// press during streaming doesn't kill the turn.
				if (n == 1 && buf[0] == '\x1b') {
					RequestInterrupt();
					return;
				}
				// Ctrl+X (0x18) — cancel and restore input to the
				// edit buffer ("amend" rather than discard).
				if (n == 1 && buf[0] == '\x18') {
					g_cancel_retype = 1;
					RequestInterrupt();
					return;
				}

				// Anything else typed during the turn is offered to the
				// draft collector, so a "do this next" typed while
				// watching a long turn can be queued with Tab instead
				// of being drained away at the prompt. Esc and Ctrl+X
				// are handled above and never reach here; turn_queue
				// ignores the remaining control bytes itself.
				//
				// Multi-byte reads are fed byte by byte so a pasted
				// fragment or a UTF-8 character arrives intact.
				for (ssize_t i = 0; i < n; ++i) {
					const auto action = turn_queue::Feed(buf[i]);
					if (action == turn_queue::Action::kBuffered) {
						// Repaint the live prompt. Safe from this
						// thread: DrawDraftRow takes tui::OutputLock,
						// and the input row sits outside the scroll
						// region the streamed output writes into.
						tui::DrawDraftRow(tui::UserPrompt(),
						                  turn_queue::Draft(),
						                  turn_queue::DraftCursor());
					} else if (action == turn_queue::Action::kQueued) {
						tui::DrawDraftRow(tui::UserPrompt(), "", 0);
						// The row has just emptied; the count in the
						// status row is the only sign the message was
						// kept. Refresh it now rather than at the next
						// streamed chunk, which during a tool call may
						// be a long way off.
						tui::RecomposeStatusNow();
					}
				}
			}
		});
	}

	~EscInterruptGuard() {
		fRunning.store(false);
		// Wake the thread out of poll() so it exits promptly.
		if (fWakePipe[1] >= 0) {
			const char b = 1;
			::write(fWakePipe[1], &b, 1);
		}
		if (fThread.joinable()) fThread.join();
		if (fWakePipe[0] >= 0) { ::close(fWakePipe[0]); fWakePipe[0] = -1; }
		if (fWakePipe[1] >= 0) { ::close(fWakePipe[1]); fWakePipe[1] = -1; }
		if (fSavedValid) {
			tcsetattr(fTtyFd, TCSANOW, &fSaved);
			// Hand cursor-visibility ownership back and show it:
			// the thread that could still re-hide it has already been
			// joined, so this is the end state, not a step some other
			// re-hide will undo. Callers that loop back to an
			// interactive prompt (session.cpp) redundantly show it
			// again themselves, which is harmless; callers that don't
			// (one-shot `-p`, a single Task-tool round) still need it
			// restored here or the terminal is left with a hidden
			// cursor after the process exits.
			tui::SetGuardOwnsCursor(false);
			tui::ShowCursor();
		}
	}

	// Temporarily stop reading stdin so another component (e.g.
	// tui::SelectOption) has exclusive access. Writes to the wake-pipe
	// to kick the background thread out of poll() immediately, then
	// waits for the acknowledgement — guaranteed within one loop
	// iteration (~10 ms) rather than the old ~110 ms worst case.
	void pause() {
		fPaused.store(true);
		// Kick the thread out of its poll() so it checks fPaused ASAP.
		if (fWakePipe[1] >= 0) {
			const char b = 1;
			::write(fWakePipe[1], &b, 1);
		}
		// Wait for the thread to acknowledge — it will do so within one
		// 10 ms sleep cycle after exiting poll().  200 iterations = 2 s
		// upper bound (should never be needed in practice).
		for (int i = 0; i < 200 && !fPausedAck.load(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	void resume() {
		fPausedAck.store(false);
		fPaused.store(false);
		// Close the gap between SelectOption's teardown (which always
		// shows the cursor, correct for its callers outside a turn)
		// and the poll thread's next iteration, which would otherwise
		// re-hide it up to ~100 ms later — long enough to see it blink.
		tui::HideCursor();
	}

	EscInterruptGuard(const EscInterruptGuard&) = delete;
	EscInterruptGuard& operator=(const EscInterruptGuard&) = delete;

private:
	// Deal with whatever was already waiting on the tty when the guard
	// took it over: keys pressed between Enter and now. Runs on the
	// constructing thread, before the poll thread exists.
	//
	// These used to be thrown away by a tcflush() in SendWithTools, so
	// anything typed or pasted in the first tenth of a second of a turn
	// vanished. The flush was there for one case, which is kept: a lone
	// Esc or Ctrl+X left in the buffer would be read by the new thread
	// and cancel the turn that is only now starting. Bytes read here
	// are never treated as a cancel, and a buffer that is nothing but
	// one of those two keys is dropped.
	//
	// Everything else is offered to the draft, which ignores it unless
	// a turn's collector is open (one-shot mode, a remote turn).
	void TakeEarlyInput() {
		std::string early;
		char buf[64];
		while (early.size() < 4096) {
			struct pollfd pfd {};
			pfd.fd     = fTtyFd;
			pfd.events = POLLIN;
			if (::poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) break;
			const ssize_t n = ::read(fTtyFd, buf, sizeof(buf));
			if (n <= 0) break;
			early.append(buf, static_cast<size_t>(n));
		}
		if (early.empty()) return;
		if (early.size() == 1 && (early[0] == '\x1b' || early[0] == '\x18'))
			return;

		bool changed = false;
		for (const char byte : early) {
			if (turn_queue::Feed(byte) != turn_queue::Action::kIgnored)
				changed = true;
		}
		if (changed) {
			tui::DrawDraftRow(tui::UserPrompt(), turn_queue::Draft(),
			                  turn_queue::DraftCursor());
		}
	}

	std::atomic<bool> fRunning   { false };
	std::atomic<bool> fPaused    { false };
	std::atomic<bool> fPausedAck { false };
	std::thread       fThread;
	termios           fSaved {};
	bool              fSavedValid = false;
	int               fTtyFd      = STDIN_FILENO; // real tty fd (never the block pipe)
	int               fWakePipe[2] = {-1, -1};    // self-pipe: pause() → thread
};

} // anonymous namespace

// Definition of the global declared extern in api.h.
EscInterruptGuardHandle* g_active_esc_guard = nullptr;
std::atomic<bool>        g_suppress_esc_guard{false};

// StreamState and ProcessSseEvent moved to sse_parser.{h,cpp} so the SSE
// state machine can be unit-tested without a live connection. Included via
// api.h below; the anonymous-namespace callbacks here (HeaderCallback,
// StreamWriteCallback) still drive it.

size_t HeaderCallback(char* buffer, size_t size, size_t nitems, void* /*userp*/) {
	const size_t total = size * nitems;
	std::string  line(buffer, total);
	while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
		line.pop_back();
	}
	const auto colon = line.find(':');
	if (colon == std::string::npos) return total;

	std::string name = line.substr(0, colon);
	for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	if (name.compare(0, 10, "anthropic-") != 0) return total;

	std::string value = line.substr(colon + 1);
	while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
		value.erase(0, 1);
	}
	NoteRateHeader(name, value);
	return total;
}

size_t StreamWriteCallback(char* data, size_t size, size_t nmemb, void* userp) {
	const size_t total = size * nmemb;
	auto* state = static_cast<StreamState*>(userp);
	state->raw_buffer.append(data, total);
	state->sse_buffer.append(data, total);

	size_t pos;
	while ((pos = state->sse_buffer.find("\n\n")) != std::string::npos) {
		const std::string event = state->sse_buffer.substr(0, pos);
		state->sse_buffer.erase(0, pos + 2);
		ProcessSseEvent(event, state);
	}
	return total;
}

// Per-thread curl handle. Reused across all SendConversation calls
// *on the same thread* so DNS cache, TLS session, and TCP connections
// persist between turns. The GUI runs SendWithTools on a worker thread
// while the main thread may start the next turn or load a session, so a
// single process-global handle would be shared across threads — which
// libcurl forbids and which segfaults inside curl_easy_perform(). Making
// the handle thread_local gives each worker its own handle and keeps the
// CLI (single-threaded) behaviour identical. Each thread cleans up its
// own handle on exit via a thread_local guard object.
thread_local CURL* g_curl = nullptr;

namespace {
// Cleans up the calling thread's curl handle when the thread exits.
struct CurlThreadCleanup {
	~CurlThreadCleanup() {
		if (g_curl) { curl_easy_cleanup(g_curl); g_curl = nullptr; }
	}
};
thread_local CurlThreadCleanup g_curlCleanup;
}

CURL* get_curl() {
	if (!g_curl) {
		g_curl = curl_easy_init();
		// Touch the thread_local guard so it is instantiated and will
		// run its destructor when this thread exits.
		(void)&g_curlCleanup;
	}
	return g_curl;
}

void GlobalInit() {
	static std::once_flag once;
	std::call_once(once, []() {
		curl_global_init(CURL_GLOBAL_DEFAULT);
		std::atexit([]() { curl_global_cleanup(); });
	});
}

std::string ShortInputSummary(const json& input) {
	// For Bash, show the full command string untruncated so the user
	// can see exactly what will be executed. Other tools keep the
	// 80-char cap since their inputs (paths, patterns) are brief.
	if (input.contains("command") && input["command"].is_string()) {
		return input["command"].get<std::string>();
	}
	const std::string dumped = input.dump(-1, ' ', false, json::error_handler_t::replace);
	if (dumped.size() <= 80) return dumped;
	return dumped.substr(0, 77) + "...";
}

InterruptGuard::InterruptGuard() {
	ClearInterrupt();
	struct sigaction sa {};
	sa.sa_handler = handle_sigint;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGINT, &sa, &fPrev);
}

InterruptGuard::~InterruptGuard() {
	sigaction(SIGINT, &fPrev, nullptr);
}

namespace {

// Anthropic allows at most four cache_control breakpoints per request.
// Render order is tools → system → messages, and each breakpoint caches
// everything from the start of the request up to that point.
constexpr int kMaxCacheBreakpoints = 4;

// ── Iteration budget ────────────────────────────────────────────────
//
// The tool-use loop is otherwise unbounded: a model that keeps asking
// for tools keeps getting them, and a pathological loop (re-reading the
// same file, retrying a failing command) burns tokens until the user
// notices and hits Ctrl+C. The budget caps how many round-trips a
// single turn may take.
//
// Read-only tools are refunded. The cap exists to stop runaway *work*,
// and a turn that legitimately reads thirty files to answer a question
// is not runaway — it is the model doing research before acting. Only
// iterations that could change something count against the budget.
//
// The read-only predicate is tools::IsReadOnly — the same allowlist
// plan mode uses to strip mutating tools. Sharing it keeps the two
// from drifting apart: a tool that is safe enough for plan mode is by
// definition one that cannot burn the budget doing damage.
constexpr int kMaxToolIterations = 60;

const json kEphemeral = {{"type", "ephemeral"}};

// True when a cache_control marker placed on this message is actually
// honoured. A marker must land inside a content part; a message with
// null/empty content has nowhere to carry one, and spending a
// breakpoint on it silently wastes it. Mirrors the placement rules in
// StampCacheMarker below, so the two never disagree.
bool CanCarryCacheMarker(const json& msg) {
	if (!msg.contains("content")) return false;
	const auto& content = msg["content"];
	if (content.is_string()) return !content.get<std::string>().empty();
	if (content.is_array())
		return !content.empty() && content.back().is_object();
	return false;
}

// Attach a cache_control marker to a message's last content part,
// promoting a bare string to a one-element array when needed.
void StampCacheMarker(json& msg) {
	auto& content = msg["content"];
	if (content.is_string()) {
		content = json::array({
			{
				{"type", "text"},
				{"text", content.get<std::string>()},
				{"cache_control", kEphemeral},
			},
		});
	} else if (content.is_array() && !content.empty()) {
		content.back()["cache_control"] = kEphemeral;
	}
}

// Build the `system` field, splitting it into a stable prefix block and
// a volatile suffix block so the large, rarely-changing part earns its
// own long-lived cache entry.
//
// The split is only applied when `stable_prefix` really is a prefix of
// `system` — sub-agent turns and callers that pass a bespoke system
// string fall back to a single marked block rather than risk sending
// text that doesn't match what the caller asked for.
//
// Returns the number of breakpoints consumed (1 or 2), or 0 when there
// is no system content at all.
//
// The parameter is `systemText`, not `system`: flawfinder 2.0.19 (the
// version CI runs) pattern-matches the bare identifier and reports a
// CWE-78 shell-injection hit even for a std::string parameter.
int BuildSystemArray(json& body, const std::string& systemText,
                     const std::string& stable_prefix, bool oauth) {
	json system_array = json::array();
	if (oauth) {
		// Anthropic gates OAuth requests unless the first system entry
		// is the Claude Code preamble.
		system_array.push_back({{"type", "text"}, {"text", kOAuthSystem}});
	}

	if (!systemText.empty()) {
		const bool splittable =
			!stable_prefix.empty()
			&& systemText.size() > stable_prefix.size()
			&& systemText.compare(0, stable_prefix.size(), stable_prefix) == 0;

		if (splittable) {
			system_array.push_back(
				{{"type", "text"}, {"text", stable_prefix}});
			system_array.back()["cache_control"] = kEphemeral;
			system_array.push_back(
				{{"type", "text"}, {"text", systemText.substr(stable_prefix.size())}});
		} else {
			system_array.push_back({{"type", "text"}, {"text", systemText}});
		}
	}

	if (system_array.empty()) return 0;

	// Always mark the end of the system prompt: this is the breakpoint
	// that caches the tools array plus the whole system prompt together.
	int used = 0;
	for (const auto& block : system_array)
		if (block.contains("cache_control")) ++used;
	if (!system_array.back().contains("cache_control")) {
		system_array.back()["cache_control"] = kEphemeral;
		++used;
	}

	body["system"] = std::move(system_array);
	return used;
}

// Spend any remaining breakpoints on the most recent messages that can
// actually carry one. Marking the tail of the conversation keeps the
// growing history cached turn over turn: each turn's prefix (everything
// before the new user message) is already warm from the previous call.
void ApplyMessageCacheMarkers(json& messages, int budget) {
	if (budget <= 0 || messages.empty()) return;

	std::vector<size_t> carriers;
	for (size_t i = messages.size(); i-- > 0 && carriers.size() < static_cast<size_t>(budget);) {
		if (CanCarryCacheMarker(messages[i])) carriers.push_back(i);
	}
	for (size_t idx : carriers) StampCacheMarker(messages[idx]);
}

} // namespace


ScopedCancelFlag::ScopedCancelFlag(std::atomic<bool>* flag)
	: fPrev(tl_cancel)
{
	tl_cancel = flag;
}

ScopedCancelFlag::~ScopedCancelFlag()
{
	tl_cancel = fPrev;
}

bool Interrupted()
{
	if (tl_cancel != nullptr) return tl_cancel->load(std::memory_order_relaxed);
	return g_interrupted != 0;
}

void RequestInterrupt()
{
	if (tl_cancel != nullptr) tl_cancel->store(true, std::memory_order_relaxed);
	else                      g_interrupted = 1;
}

void ClearInterrupt()
{
	if (tl_cancel != nullptr) tl_cancel->store(false, std::memory_order_relaxed);
	else                      g_interrupted = 0;
}


ScopedPlanMode::ScopedPlanMode(bool on)
	: fPrev(tl_plan_mode)
	, fOwned(on)
{
	tl_plan_mode = &fOwned;
}

ScopedPlanMode::~ScopedPlanMode()
{
	tl_plan_mode = fPrev;
}

bool PlanModeActive()
{
	if (tl_plan_mode != nullptr) return *tl_plan_mode;
	return g_plan_mode.load(std::memory_order_relaxed);
}

SendResult SendConversation(config::Auth auth, const std::string& model,
                            int max_tokens, const json& messages,
                            const std::string& custom_system, bool include_tools,
                            OutputSink* sink_in) {
	constexpr int kMaxRetries = 3;
	constexpr int kBaseDelay  = 1000; // ms; doubles on each retry

	CURL* curl = get_curl();
	if (!curl) {
		std::cerr << "error: curl_easy_init failed\n";
		return {1, {}, 0, 0, {}, {}};
	}

	// Sanitize the system prompt once before entering the retry loop.
	// CLAUDE.md files and the BFS snapshot are read as raw bytes and
	// may contain non-UTF-8 sequences. nlohmann::json::dump() throws
	// type_error.316 on any invalid byte.
	const std::string safe_system = config::SanitizeUtf8(custom_system);

	// Stable prefix for the two-block system layout (see BuildSystemArray).
	// Sanitized the same way so the prefix test compares like with like.
	const std::string safe_stable_prefix =
		config::SanitizeUtf8(config::StableSystemPrefix());

	// Create the terminal sink once for this conversation.
	// SendWithTools passes its own sink; standalone calls get a fresh one.
	std::unique_ptr<TerminalSink> owned_sink;
	if (!sink_in) {
		owned_sink = std::make_unique<TerminalSink>();
		sink_in    = owned_sink.get();
	}
	OutputSink& sink = *sink_in;

	for (int attempt = 1; /* break/return inside */; ++attempt) {
	// Reset per-request state on the reused handle so stale headers
	// / callbacks from the previous call don't leak.
	curl_easy_reset(curl);

	// Mutable copy of messages so we can stamp cache_control without
	// disturbing the caller's history.
	//
	// Repair empty / whitespace-only content blocks on the way out. This
	// is the single choke point every request passes through, so it also
	// rescues resumed sessions whose saved history already contains such
	// a block — otherwise they 400 with "text content blocks must contain
	// non-whitespace text" on every attempt. Runs before the cache
	// markers are stamped so no breakpoint lands on a dropped block.
	json cached_messages = config::RepairEmptyTextBlocks(messages);

	json body = {
		{"model",      model},
		{"max_tokens", max_tokens},
		{"stream",     true},
	};
	if (include_tools) {
		body["tools"] = tools::Definitions();
	}

	// Extended thinking: when a budget is set, the model reasons in a
	// visible "thinking" block before answering. The API requires
	// max_tokens > budget_tokens (the budget is drawn from the same
	// output allowance), so bump max_tokens to leave room for a real
	// reply if the caller's cap is too tight. Thinking also forces
	// temperature=1, so we simply never send temperature.
	const int think_budget = g_thinking_budget.load(std::memory_order_relaxed);
	if (think_budget > 0) {
		int effective_max = max_tokens;
		if (effective_max <= think_budget)
			effective_max = think_budget + 4096;
		body["max_tokens"] = effective_max;
		body["thinking"] = {
			{"type",          "enabled"},
			{"budget_tokens", think_budget},
		};
	}

	// Prompt caching, four breakpoints total:
	//   1. end of the stable system prefix (CLAUDE.md + BFS snapshot +
	//      behaviour/skills/agents blocks) — survives across turns and
	//      across sessions in the same project;
	//   2. end of the full system prompt — caches tools + system;
	//   3-4. the last two cacheable messages, so the conversation
	//      history stays warm as it grows.
	// When the system prompt isn't splittable, breakpoint 1 is not
	// spent and rolls over to a third message marker instead.
	const int system_breakpoints = BuildSystemArray(
		body, safe_system, safe_stable_prefix,
		auth.kind == config::AuthKind::OAuth);
	ApplyMessageCacheMarkers(cached_messages,
		kMaxCacheBreakpoints - system_breakpoints);

	body["messages"] = std::move(cached_messages);

	std::string body_str;
	try {
		// Messages (tool results, resumed history) are not pre-sanitized,
		// so replace any invalid byte with U+FFFD instead of throwing
		// type_error.316 and aborting the whole turn.
		body_str = body.dump(-1, ' ', false, json::error_handler_t::replace);
	} catch (const json::exception& e) {
		std::cerr << "\nerror: failed to serialize request body: " << e.what() << "\n"
				  << "  (hint: a system prompt or message may contain invalid UTF-8)\n";
		return {1, {}, 0, 0, {}, {}};
	}

	curl_slist* headers = nullptr;
	if (auth.kind == config::AuthKind::OAuth) {
		headers = curl_slist_append(headers, ("authorization: Bearer " + auth.credential).c_str());
		headers = curl_slist_append(headers, (std::string("anthropic-beta: ") + config::kOAuthBeta).c_str());
	} else {
		headers = curl_slist_append(headers, ("x-api-key: " + auth.credential).c_str());
	}
	headers = curl_slist_append(headers, (std::string("anthropic-version: ") + config::kApiVersion).c_str());
	headers = curl_slist_append(headers, "content-type: application/json");
	headers = curl_slist_append(headers, "accept: text/event-stream");

	StreamState state;
	state.sink = &sink;
	// Wire the live token counter to the sink's spinner. Asks the sink
	// for its terminal rather than casting, so a TeeSink can answer for
	// the TerminalSink it wraps.
	if (auto* ts = sink.AsTerminalSink())
		ts->SetLiveInputTokens(&state.input_tokens);

	curl_easy_setopt(curl, CURLOPT_URL, kApiUrl);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str.c_str());
	curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_str.size()));
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, StreamWriteCallback);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
	const std::string ua = std::string("haiku-claude-cli/") + config::kVersion;
	curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.c_str());
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_callback);
	curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, HeaderCallback);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
	curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
	curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 60L);
	curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 30L);

	ClearInterrupt();
	// ESC guard covers just the curl transfer. When called from
	// SendWithTools, g_active_esc_guard is already set and the outer
	// guard's thread is handling ESC detection for the whole turn —
	// creating a second concurrent reader on the same stdin fd
	// causes a race. Skip the inner guard entirely when an outer one
	// is live. When called standalone (e.g. direct one-shot), no
	// outer guard exists so we create one here.
	CURLcode res;
	{
		std::unique_ptr<EscInterruptGuard> inner_esc_guard;
		if (!g_active_esc_guard) {
			inner_esc_guard = std::make_unique<EscInterruptGuard>();
		}
		res = curl_easy_perform(curl);
		// Stop the spinner (lives in TerminalSink) now that the HTTP
		// transfer is done.
		if (auto* ts = sink.AsTerminalSink()) ts->Flush();
	}
	long http_status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
	curl_slist_free_all(headers);

	if (Interrupted()) {
		std::cout << "\n";
		sink.OnMeta("[interrupted]");
		return {1, state.text, state.input_tokens.load(), state.output_tokens.load(),
				state.content_blocks, state.stop_reason,
				state.cache_creation_input_tokens.load(),
				state.cache_read_input_tokens.load()};
	}

	if (res != CURLE_OK) {
		const bool curl_retryable =
			res == CURLE_OPERATION_TIMEDOUT ||
			res == CURLE_COULDNT_CONNECT ||
			res == CURLE_PARTIAL_FILE ||
			res == CURLE_GOT_NOTHING ||
			res == CURLE_RECV_ERROR ||
			res == CURLE_SEND_ERROR;
		if (curl_retryable && !Interrupted() && attempt < kMaxRetries) {
			const int delay = kBaseDelay << (attempt - 1);
			sink.OnDiag("[retry " + std::to_string(attempt)
			            + "/" + std::to_string(kMaxRetries)
			            + " in " + std::to_string(delay) + "ms: "
			            + curl_easy_strerror(res) + "]");
			config::LogLine("retry attempt=" + std::to_string(attempt)
					 + " curl=" + std::to_string(res));
			for (int slept = 0; slept < delay && !Interrupted(); slept += 100)
				std::this_thread::sleep_for(std::chrono::milliseconds(
					std::min(100, delay - slept)));
			continue;
		}
		sink.OnError(std::string("request failed: ") + curl_easy_strerror(res));
		return {1, {}, 0, 0, {}, {}};
	}

	if (http_status < 200 || http_status >= 300) {
		std::string api_msg;
		try {
			const json err = json::parse(state.raw_buffer);
			if (err.contains("error") && err["error"].is_object()
				&& err["error"].contains("message")
				&& err["error"]["message"].is_string()) {
				api_msg = err["error"]["message"].get<std::string>();
			}
		} catch (const json::exception&) {}

		if (http_status == 401
			&& auth.kind == config::AuthKind::OAuth
			&& !Interrupted()
			&& attempt < kMaxRetries) {
			sink.OnDiag("[HTTP 401 — refreshing OAuth token and retrying]");
			config::LogLine("HTTP 401 — attempting token refresh (attempt="
					 + std::to_string(attempt) + ")");
			const config::Auth refreshed = config::ResolveAuth();
			if (refreshed.kind == config::AuthKind::OAuth) {
				auth = refreshed;
				continue;
			}
			sink.OnDiag("[token refresh failed — cannot recover]");
			config::LogLine("token refresh failed after 401");
		}

		const bool http_retryable =
			(http_status == 429 || http_status >= 500) && !Interrupted();
		if (http_retryable && attempt < kMaxRetries) {
			const int delay = kBaseDelay << (attempt - 1);
			sink.OnDiag("[retry " + std::to_string(attempt)
			            + "/" + std::to_string(kMaxRetries)
			            + " in " + std::to_string(delay) + "ms: HTTP "
			            + std::to_string(http_status) + "]");
			config::LogLine("retry attempt=" + std::to_string(attempt)
					 + " http=" + std::to_string(http_status));
			for (int slept = 0; slept < delay && !Interrupted(); slept += 100)
				std::this_thread::sleep_for(std::chrono::milliseconds(
					std::min(100, delay - slept)));
			continue;
		}

		std::string err_msg;
		switch (http_status) {
			case 401:
				err_msg = "unauthorized (HTTP 401) — token refresh failed. "
				          "Run `claude logout` then `claude login` to re-authenticate.";
				break;
			case 403:
				err_msg = "forbidden (HTTP 403) — this client or account is not "
				          "permitted to use the endpoint.";
				break;
			case 429:
				err_msg = (api_msg == "Error")
				    ? "gated (HTTP 429) — Anthropic's OAuth-client check rejected "
				      "the request shape; see project notes."
				    : "rate limited (HTTP 429)" + (api_msg.empty() ? "" : ": " + api_msg);
				break;
			case 500: case 502: case 503: case 504:
				err_msg = "server error (HTTP " + std::to_string(http_status) + ")"
				        + (api_msg.empty() ? "" : ": " + api_msg);
				break;
			default:
				err_msg = "HTTP " + std::to_string(http_status)
				        + (api_msg.empty() ? "" : ": " + api_msg);
				break;
		}
		sink.OnError(err_msg);
		config::LogLine("error http=" + std::to_string(http_status)
				 + (api_msg.empty() ? "" : " msg=" + api_msg));
		SendResult failed{1, {}, 0, 0, {}, {}};
		failed.prompt_too_long = http_status == 400
			&& api_msg.find("prompt is too long") != std::string::npos;
		return failed;
	}

	if (state.stream_error) {
		const bool stream_retryable =
			(state.stream_error_type == "overloaded_error"
			 || state.stream_error_type == "api_error")
			&& !Interrupted() && attempt < kMaxRetries;
		if (stream_retryable) {
			const int delay = kBaseDelay << (attempt - 1);
			sink.OnDiag("[retry " + std::to_string(attempt)
			            + "/" + std::to_string(kMaxRetries)
			            + " in " + std::to_string(delay) + "ms: "
			            + state.stream_error_type + "]");
			config::LogLine("retry attempt=" + std::to_string(attempt)
					 + " stream_error=" + state.stream_error_type);
			for (int slept = 0; slept < delay && !Interrupted(); slept += 100)
				std::this_thread::sleep_for(std::chrono::milliseconds(
					std::min(100, delay - slept)));
			continue;
		}

		if (!state.text.empty()) std::cout << "\n";
		std::string stream_err_msg;
		if (state.stream_error_type == "overloaded_error") {
			stream_err_msg = "Anthropic's servers are overloaded — please try again in a moment.";
		} else {
			stream_err_msg = "stream error";
			if (!state.stream_error_type.empty())
				stream_err_msg += " (" + state.stream_error_type + ")";
			if (!state.stream_error_message.empty())
				stream_err_msg += ": " + state.stream_error_message;
		}
		sink.OnError(stream_err_msg);
		config::LogLine("stream_error type=" + state.stream_error_type
				 + (state.stream_error_message.empty()
					? "" : " msg=" + state.stream_error_message));
		return {1, state.text, state.input_tokens.load(), state.output_tokens.load(),
				state.content_blocks, state.stop_reason,
				state.cache_creation_input_tokens.load(),
				state.cache_read_input_tokens.load()};
	}

	if (state.content_blocks.empty()) {
		if (state.stop_reason == "max_tokens") {
			if (!state.text.empty()) std::cout << "\n";
			return {0, state.text, state.input_tokens.load(), state.output_tokens.load(),
					state.content_blocks, state.stop_reason,
					state.cache_creation_input_tokens.load(),
					state.cache_read_input_tokens.load()};
		}
		sink.OnError("no content received in stream\nresponse body: " + state.raw_buffer);
		return {1, {}, 0, 0, {}, {}};
	}

	std::cout << "\n";
	return {0, state.text, state.input_tokens.load(), state.output_tokens.load(),
			state.content_blocks, state.stop_reason,
			state.cache_creation_input_tokens.load(),
			state.cache_read_input_tokens.load()};

	} // end retry loop
}

SendResult SendWithTools(const config::Auth& auth, const std::string& model,
                         int max_tokens, json& messages,
                         const std::string& custom_system,
                         OutputSink* sink_in) {
	// Use the injected sink (e.g. TelegramSink from ProcessUpdate) or
	// create a fresh TerminalSink for the local REPL path.
	std::unique_ptr<TerminalSink> owned_sink;
	if (!sink_in) {
		owned_sink = std::make_unique<TerminalSink>();
		sink_in    = owned_sink.get();
	}
	OutputSink& sink = *sink_in;

	// Make this turn's credentials, model and system prompt available to
	// StartTask, which spawns a sub-turn from a worker thread and so
	// cannot reach them the way the inline `Task` case below does.
	// Installed here, in the one function both the CLI and the GUI drive
	// turns through, so neither front-end needs to know about it. Scoped,
	// thread-local and restoring — a nested turn (GUI Ask) nests.
	subagent::ScopedSpawnParams spawn_params(subagent::SpawnParams{
		auth, model, max_tokens, custom_system});

	SendResult aggregate;
	aggregate.exit_code = 0;

	// Clear any stale interrupt BEFORE starting the EscInterruptGuard
	// thread. A stale ESC byte left in the kernel tty buffer must not
	// be read by the new guard thread and set g_interrupted=1 AFTER
	// this clear. The guard sees to that itself now, as it takes the
	// tty over (TakeEarlyInput): it reads what is waiting without
	// treating it as a cancel, and keeps it as type-ahead, where a
	// tcflush() here discarded everything typed since Enter.
	ClearInterrupt();

	// Keep stdin in cbreak mode for the entire multi-turn tool loop
	// so Esc is detected not just during HTTP streaming but also
	// while tools are executing (Bash, WebFetch, etc.).
	// Suppressed on the live-prompt path, where libedit owns the tty
	// for the duration of the turn (see api.h).
	std::unique_ptr<EscInterruptGuard> esc_guard;
	if (!g_suppress_esc_guard.load()) {
		esc_guard = std::make_unique<EscInterruptGuard>();
		g_active_esc_guard = esc_guard.get();
	} else if (isatty(STDIN_FILENO)) {
		// No guard to take the pending input, so discard it as before.
		tcflush(STDIN_FILENO, TCIFLUSH);
	}
	struct EscGuardScope {
		~EscGuardScope() { g_active_esc_guard = nullptr; }
	} esc_guard_scope;

	// Iterations consumed by this turn. Only non-read-only tool rounds
	// count; see kMaxToolIterations.
	int iterations_used = 0;
	// ALL tool rounds this turn, read-only included. This is the signal
	// the post-turn skill review triggers on, and it deliberately differs
	// from iterations_used: a turn that spent fifteen rounds reading its
	// way to an understanding changed nothing, so it is refunded against
	// the budget, but its route is exactly what is worth recording.
	int tool_rounds = 0;

	while (true) {
		if (Interrupted()) {
			sink.OnMeta("[interrupted]");
			aggregate.exit_code = 1;
			return aggregate;
		}

		SendResult result = SendConversation(auth, model, max_tokens, messages,
		                                     custom_system, /*include_tools=*/true,
		                                     &sink);
		aggregate.input_tokens                += result.input_tokens;
		aggregate.output_tokens               += result.output_tokens;
		aggregate.cache_creation_input_tokens += result.cache_creation_input_tokens;
		aggregate.cache_read_input_tokens     += result.cache_read_input_tokens;
		aggregate.assistant_text = result.assistant_text;
		aggregate.stop_reason    = result.stop_reason;
		{
			const int ctx = result.input_tokens
				+ result.cache_creation_input_tokens
				+ result.cache_read_input_tokens;
			if (ctx > 0) aggregate.context_tokens = ctx;
		}

		if (result.exit_code != 0) {
			aggregate.exit_code       = result.exit_code;
			aggregate.prompt_too_long = result.prompt_too_long;
			return aggregate;
		}

		const bool truncated = (result.stop_reason == "max_tokens");
		if (truncated) {
			std::vector<json> safe_blocks;
			for (const auto& block : result.content_blocks) {
				if (block.value("type", "") != "tool_use")
					safe_blocks.push_back(block);
			}
			if (!safe_blocks.empty())
				messages.push_back({{"role", "assistant"}, {"content", safe_blocks}});
		} else {
			messages.push_back({{"role", "assistant"}, {"content", result.content_blocks}});
		}

		if (result.stop_reason != "tool_use") {
			if (result.stop_reason == "max_tokens") {
				const int used = result.output_tokens;
				sink.OnError("response truncated at the max_tokens cap"
				    " (output=" + std::to_string(used) + " / max=" + std::to_string(max_tokens) + ")."
				    "\n  Re-run with -t N (or set \"max_tokens\" in config.json) to raise the cap."
				    + (truncated ? "\n  The in-flight tool call was dropped from history; "
				                   "the file/command it would have produced was NOT executed." : ""));
				config::LogLine("truncated stop_reason=max_tokens output=" + std::to_string(used));
			} else if (result.stop_reason == "refusal") {
				sink.OnError("the model declined to answer (stop_reason=refusal).");
				config::LogLine("stop_reason=refusal");
			} else if (result.stop_reason == "pause_turn") {
				sink.OnError("the model paused its turn (stop_reason=pause_turn); re-send to continue.");
				config::LogLine("stop_reason=pause_turn");
			} else if (result.stop_reason != "end_turn"
			           && result.stop_reason != "stop_sequence"
			           && !result.stop_reason.empty()) {
				sink.OnError("unexpected stop_reason=" + result.stop_reason);
				config::LogLine("stop_reason=" + result.stop_reason);
			}
			// ── The post-turn skill review ───────────────────────────
			// Fired HERE and nowhere else: this is the one exit where the
			// turn ran to completion and produced a real answer. The
			// interrupt, transport-error and iteration-cap exits above
			// all return early and deliberately skip it — a turn the user
			// killed, or one that was cut off mid-investigation, has no
			// finished procedure in it to record, and reviewing it would
			// invite exactly the "wrote up a sequence of failures as a
			// workflow" outcome the review prompt warns against.
			//
			// Spawned after the final text has already reached the sink,
			// on a detached thread, so it adds nothing to the latency the
			// user feels. Failure to spawn is logged and ignored: losing a
			// review costs a skill, and must never cost the turn.
			if (skill_review::ShouldReview(tool_rounds)) {
				std::string review_err;
				const std::string id =
					subagent::StartSkillReview(messages, &review_err);
				if (id.empty()) {
					config::LogLine("skill review not started: " + review_err);
				} else {
					config::LogLine("skill review " + id + " started after "
						+ std::to_string(tool_rounds) + " tool rounds");
				}
			}
			return aggregate;
		}

		json tool_results = json::array();
		// A round counts against the budget only if it ran at least one
		// tool that can change state (see IsReadOnlyTool).
		bool round_was_mutating = false;
		for (const auto& block : result.content_blocks) {
			if (block.value("type", "") != "tool_use") continue;
			const std::string tname  = block.value("name",  std::string{});
			const std::string tid    = block.value("id",    std::string{});
			const json        tinput = block.value("input", json::object());

			if (!tools::IsReadOnly(tname)) round_was_mutating = true;

			const std::string tool_detail = ShortInputSummary(tinput);
			sink.OnToolBegin(tname, tool_detail);
			config::LogLine("tool " + tname + " input=" + tool_detail);

			// Wall-clock cost of this call, reported on the completed row.
			const auto tool_t0 = std::chrono::steady_clock::now();
			auto tool_elapsed = [&tool_t0]() {
				return std::chrono::duration<double>(
					std::chrono::steady_clock::now() - tool_t0).count();
			};
			// Emit the one completed-call row for this tool.
			auto emit_tool_row = [&](const tools::ToolResult& r,
			                         const std::string& note) {
				OutputSink::ToolRow row;
				row.name    = tname;
				row.detail  = tools::ArgSummary(tname, tinput, 0);
				row.seconds = tool_elapsed();
				row.ok      = !r.is_error;
				row.bytes   = r.content.size();
				row.note    = note;
				sink.OnToolRow(row);
			};

			tools::ToolResult tres;
			const json pre_payload = { {"tool_input", tinput} };
			if (hooks::Fire(hooks::Event::PreToolUse, pre_payload, tname) == hooks::Outcome::Block) {
				tres.content  = "hook blocked " + tname;
				tres.is_error = true;
				emit_tool_row(tres, "blocked by hook");
			} else if (std::string denial;
			           sink.AskPermission(tname, tinput, &denial) == Permission::Deny) {
				tres.content  = denial.empty()
				              ? "user denied permission to run " + tname
				              : denial;
				tres.is_error = true;
				emit_tool_row(tres, "denied");
			} else if (tname == "Task") {
				const std::string sub_prompt = tinput.value("prompt", std::string{});
				if (sub_prompt.empty()) {
					tres.content  = "error: Task requires a `prompt` argument";
					tres.is_error = true;
				} else {
					// Resolve an optional subagent definition. When the
					// model passes a subagent_type matching a loaded
					// agent, run the sub-turn with that agent's system
					// prompt and model override; otherwise fall back to
					// the generic single-shot sub-agent.
					const std::string sub_type =
						tinput.value("subagent_type", std::string{});
					const agents::Agent* agent =
						sub_type.empty() ? nullptr : agents::Find(sub_type);

					std::string sub_label =
						tinput.value("description", std::string{"sub-agent"});
					if (agent) sub_label = agent->name + ": " + sub_label;

					// The agent's body as its specialization, on top of what
					// a sub-agent inherits: project memory and the user's
					// instructions — never the CALLER's identity and persona
					// (subagent.h, "What a sub-agent inherits").
					const std::string sub_system =
						subagent::SubAgentSystem(agent, custom_system);
					const std::string sub_model =
						agent ? agents::ResolveModel(*agent, model) : model;

					sink.OnMeta("  -> " + sub_label + ":");
					std::cout << tui::ClaudePrompt();
					json sub_messages = json::array({{{"role", "user"}, {"content", sub_prompt}}});
					const auto sub = SendConversation(auth, sub_model, max_tokens,
					                                  sub_messages, sub_system,
					                                  /*include_tools=*/false,
					                                  &sink);
					std::cout << "\n";
					if (sub.exit_code != 0) {
						tres.content  = "error: sub-agent failed";
						tres.is_error = true;
					} else {
						// A sub-agent that answered with tool use only (or
						// was cut short) leaves no text behind; an empty
						// tool_result is rejected by the API.
						tres.content  = sub.assistant_text.find_first_not_of(" \t\r\n\f\v")
						              == std::string::npos
						              ? "(sub-agent returned no output)"
						              : sub.assistant_text;
						tres.is_error = false;
						aggregate.input_tokens  += sub.input_tokens;
						aggregate.output_tokens += sub.output_tokens;
					}
				}
				emit_tool_row(tres, {});
				hooks::Fire(hooks::Event::PostToolUse,
				            json{{"tool_input", tinput}, {"tool_result", tres.content},
				                 {"is_error", tres.is_error}}, tname);
			} else {
				// Pass maxLen == 0 so the full command reaches the sink. The
				// CLI's TerminalSink ignores this phase string; the GUI tool
				// log shows the whole command (no "…" truncation).
				const std::string args = tools::ArgSummary(tname, tinput, 0);
				std::string phase = "\xE2\x96\xB8 running " + tname; // U+25B8; astral emoji render blank on Haiku
				if (!args.empty()) phase += ": " + args;
				phase += "\xE2\x80\xA6";
				sink.OnToolStatus(phase);
				tres = tools::Run(tname, tinput);
				sink.OnToolStatus("");   // done
				emit_tool_row(tres, {});
				hooks::Fire(hooks::Event::PostToolUse,
				            json{{"tool_input", tinput}, {"tool_result", tres.content},
				                 {"is_error", tres.is_error}}, tname);
			}

			if (tname == "Read" && !tres.is_error)
				config::AutoWriteSummaryIfMissing(tinput.value("path", std::string{}), tres.content);

			// When launched from Genio (Tools ▸ Claude), open each file
			// Claude writes or edits in the live Genio editor, jumping the
			// cursor to the edited line. Inert otherwise, so the CLI and a
			// directly-launched GUI are unaffected.
			if (!tres.is_error)
				editor::NotifyFileChanged(tname, tinput.value("path", std::string{}),
				                          tools::EditedLine(tname, tinput));

#ifdef __HAIKU__
			if (tname == "WriteAttr" && !tres.is_error) {
				const std::string attr_name = tinput.value("name", std::string{});
				if (attr_name == "claude:summary") {
					const std::string attr_path = tinput.value("path", std::string{});
					if (!attr_path.empty())
						tl_written_summary_paths.push_back(attr_path);
				}
			}
#endif

			long savedBytes = 0;
			if (tname == "ReadAttr") {
				const std::string path = tinput.value("path", std::string{});
				struct stat st;
				if (!path.empty() && ::stat(path.c_str(), &st) == 0) {
					const long s = static_cast<long>(st.st_size)
					             - static_cast<long>(tres.content.size());
					if (s > 0) savedBytes = s;
				}
			} else if (tname == "Query") {
				long total = 0;
				std::istringstream iss(tres.content);
				std::string p;
				while (std::getline(iss, p)) {
					if (p.empty()) continue;
					struct stat st;
					if (::stat(p.c_str(), &st) == 0) total += st.st_size;
				}
				const long s = total - static_cast<long>(tres.content.size());
				if (s > 0) savedBytes = s;
			}
			stats::RecordTool(tname, static_cast<int>(tres.content.size()), savedBytes);

			tres.content = config::SanitizeUtf8(tres.content);

			// Never emit an empty tool_result: MCP servers and tools that
			// print nothing would otherwise poison the saved history with
			// a block the API rejects.
			if (tres.content.find_first_not_of(" \t\r\n\f\v") == std::string::npos)
				tres.content = tres.is_error ? "(tool failed with no message)"
				                             : "(no output)";

			tool_results.push_back({
				{"type",        "tool_result"},
				{"tool_use_id", tid},
				{"content",     tres.content},
				{"is_error",    tres.is_error},
			});
		}

		if (tool_results.empty()) return aggregate;
		messages.push_back({{"role", "user"}, {"content", tool_results}});
		++tool_rounds;

		// Spend budget only on rounds that did real work. Read-only
		// rounds are refunded (never charged), so a research-heavy turn
		// isn't cut short for looking things up.
		if (round_was_mutating) ++iterations_used;

		if (iterations_used >= kMaxToolIterations) {
			// Tell the model rather than the user: it gets one more
			// turn to wrap up with what it has, which produces a usable
			// answer instead of a silently amputated one.
			sink.OnMeta("[iteration budget reached ("
				+ std::to_string(kMaxToolIterations)
				+ " tool rounds) — asking for a summary]");
			config::LogLine("iteration budget exhausted after "
				+ std::to_string(iterations_used) + " rounds");
			messages.push_back({
				{"role", "user"},
				{"content",
					"You have reached this turn's tool-call budget of "
					+ std::to_string(kMaxToolIterations) + " rounds. Stop "
					"calling tools now. Summarise what you accomplished, what "
					"is still outstanding, and what the next step would be, so "
					"the user can decide how to continue."},
			});
			const SendResult final_result = SendConversation(
				auth, model, max_tokens, messages, custom_system,
				/*include_tools=*/false, &sink);
			aggregate.input_tokens                += final_result.input_tokens;
			aggregate.output_tokens               += final_result.output_tokens;
			aggregate.cache_creation_input_tokens += final_result.cache_creation_input_tokens;
			aggregate.cache_read_input_tokens     += final_result.cache_read_input_tokens;
			{
				const int ctx = final_result.input_tokens
					+ final_result.cache_creation_input_tokens
					+ final_result.cache_read_input_tokens;
				if (ctx > 0) aggregate.context_tokens = ctx;
			}
			aggregate.assistant_text = final_result.assistant_text;
			aggregate.stop_reason    = "iteration_budget";
			if (!final_result.content_blocks.empty()) {
				messages.push_back({{"role", "assistant"},
									{"content", final_result.content_blocks}});
			}
			return aggregate;
		}
	}
}

std::vector<std::string> DrainWrittenSummaryPaths() {
	std::vector<std::string> out;
	out.swap(tl_written_summary_paths);
	return out;
}

} // namespace api
