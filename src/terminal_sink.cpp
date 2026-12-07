#include "terminal_sink.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <termios.h>
#include <thread>
#include <unistd.h>

#include "api.h"
#include "cli_layout.h"
#include "owner_relay.h"
#include "repl.h"
#include "tools.h"
#include "tui.h"

// ---------------------------------------------------------------------------
// Forward declarations of globals from api.cpp shared by TerminalSink.
// ---------------------------------------------------------------------------

extern volatile sig_atomic_t g_interrupted;
extern volatile sig_atomic_t g_cancel_retype;

// api.h declares these; they are defined in api.cpp.
// No extra declarations needed here.

// ---------------------------------------------------------------------------
// TerminalSink
// ---------------------------------------------------------------------------

TerminalSink::TerminalSink()
{
	fSpinner = new tui::Spinner("thinking");
	fRenderer.SetSpinner(fSpinner);
	// Under the modern layout the accent bar and "✳ Claude" label open
	// the reply, so the renderer must not also stamp a "claude>" prefix.
	if (!cli_layout::IsModern())
		fRenderer.SetResponsePrefix(tui::ClaudePrompt());
}

TerminalSink::~TerminalSink()
{
	if (fSpinner) {
		fSpinner->Stop();
		delete fSpinner;
		fSpinner = nullptr;
	}
}

void TerminalSink::SetLiveInputTokens(std::atomic<int>* counter)
{
	if (fSpinner) fSpinner->SetLiveInputTokens(counter);
}

void TerminalSink::OnText(const std::string& chunk)
{
	const tui::OutputLock lock;
	// If we streamed thinking, close the dim region and add a blank line
	// before the real reply so the two are visually separated.
	CloseThinking();
	// Under the modern layout the reply opens with an accent bar and the
	// brand label instead of a bare "claude>" prefix.
	if (cli_layout::IsModern() && !fAnswerOpen) {
		// Stop the spinner *before* anything of the block is printed.
		// The spinner runs on its own thread and tears down by clearing
		// its line ("\r\x1b[2K"), so a label printed while it is still
		// alive shares that line and is erased with it — the accent bar
		// or the "✳ Claude" label came out cut. Stop() joins the render
		// thread, so once it returns the line is clear, the cursor is at
		// column 0 and no other thread writes to stdout. The classic
		// path relies on the same ordering inside
		// MarkdownRenderer::FlushPrefix(); Stop() is idempotent, so the
		// later call from there is a no-op.
		if (fSpinner) fSpinner->Stop();
		fAnswerOpen = true;
		std::cout << cli_layout::TakeGap()
		          << cli_layout::AnswerLabel() << "\n" << std::flush;
	}
	fRenderer.Write(chunk);
	// Live status refresh from the main thread: picks up the queued-draft
	// indicator while a turn streams. Throttled inside tui.
	tui::RecomposeStatusThrottled();
}

void TerminalSink::OnThinking(const std::string& chunk)
{
	const tui::OutputLock lock;
	// First thinking chunk: stop the spinner and open a dim, labelled
	// region. Subsequent chunks stream straight into it.
	if (!fInThinking) {
		if (fSpinner) fSpinner->Stop();
		fThinkingStart = static_cast<double>(std::chrono::duration_cast<
			std::chrono::milliseconds>(std::chrono::steady_clock::now()
				.time_since_epoch()).count()) / 1000.0;
		fThinkingText.clear();
		if (cli_layout::IsModern()) {
			// A dim bar opens the block; no label — the closing
			// "∴ Thought for Ns" line names it, once the duration is known.
			std::cout << cli_layout::TakeGap() << "\n"
			          << cli_layout::Separator(false) << "\n\x1b[2m" << std::flush;
		} else {
			std::cout << "\n" << tui::Dim("\xE2\x88\xB4 thinking\xE2\x80\xA6") // U+2234; astral renders blank
			          << "\n\x1b[2m" << std::flush;
		}
		fInThinking = true;
	}
	fThinkingText += chunk;
	std::cout << chunk << std::flush;
}

// Close an open thinking region. Under the modern layout this prints
// the "∴ Thought for 3s · Title" summary and the dim closing bar;
// under classic it just resets the dim attribute as before.
void TerminalSink::CloseThinking()
{
	if (!fInThinking) return;
	fInThinking = false;

	if (!cli_layout::IsModern()) {
		std::cout << "\x1b[0m\n" << std::flush;
		return;
	}

	const double now = static_cast<double>(std::chrono::duration_cast<
		std::chrono::milliseconds>(std::chrono::steady_clock::now()
			.time_since_epoch()).count()) / 1000.0;
	const double elapsed = fThinkingStart > 0.0 ? now - fThinkingStart : 0.0;

	std::cout << "\x1b[0m\n"
	          << cli_layout::ThoughtLine(elapsed, fThinkingText) << "\n"
	          << cli_layout::ClosingSeparator(false) << "\n" << std::flush;
	fThinkingText.clear();
}

void TerminalSink::OnMeta(const std::string& text)
{
	const tui::OutputLock lock;
	std::cout << tui::Meta(text) << "\n";
}

void TerminalSink::OnDiag(const std::string& text)
{
	const tui::OutputLock lock;
	std::cerr << tui::Dim(text) << "\n";
}

void TerminalSink::OnError(const std::string& text)
{
	const tui::OutputLock lock;
	std::cerr << "\n" << tui::ErrorLabel() << " " << text << "\n";
}

void TerminalSink::OnToolStatus(const std::string& phase)
{
	// Close any open thinking region before a tool line lands.
	CloseThinking();
	// For the terminal, the thinking spinner stops when a tool starts.
	// The completed tool row announces what ran.
	if (phase.empty() && fSpinner) {
		fSpinner->Stop();
	}
	// Non-empty phase during tool execution: the spinner may have already
	// been stopped; nothing to update in the terminal model.
	(void)phase;
}

// The pre-announce. Under the modern layout the completed row carries
// the same information with a duration attached, so announcing twice
// is pure noise; classic keeps the legacy notice.
void TerminalSink::OnToolBegin(const std::string& name,
                               const std::string& detail)
{
	if (cli_layout::IsModern()) return;
	OnMeta("[tool: " + name + " " + detail + "]");
}

void TerminalSink::OnToolRow(const ToolRow& row)
{
	const tui::OutputLock lock;
	CloseThinking();
	// Same ordering rule as OnText: the spinner clears its line when it
	// stops, so it must be gone before the row is printed. OnToolStatus()
	// usually stops it first, but a row is not guaranteed to be preceded
	// by one, and Stop() is idempotent.
	if (fSpinner) fSpinner->Stop();
	// A tool row ends the answer block: text arriving after it opens a
	// new one, exactly as a fresh reply would.
	fAnswerOpen = false;

	if (!cli_layout::IsModern()) {
		OnMeta(row.ok
			? "[tool: " + row.name + " -> " + std::to_string(row.bytes) + " bytes]"
			: "[tool: " + row.name + " -> error]");
		return;
	}

	cli_layout::NoteTool(row.name, row.ok);
	std::cout << cli_layout::TakeGap()
	          << cli_layout::ToolRow(row.name, row.detail, row.seconds,
	                                 row.ok, row.note)
	          << "\n" << std::flush;
}

void TerminalSink::Flush()
{
	// Close any open thinking region (e.g. a thinking-then-tool_use turn
	// that never emitted assistant text).
	CloseThinking();
	if (fSpinner) { fSpinner->Stop(); }
	fRenderer.Flush();
	fAnswerOpen = false;
}

// ---------------------------------------------------------------------------
// AskPermission — lifted from PromptPermission() in api.cpp
// ---------------------------------------------------------------------------

// Build a short one-line summary of a tool's input for display.
static std::string ShortInputSummary(const nlohmann::json& input)
{
	if (input.contains("command") && input["command"].is_string())
		return input["command"].get<std::string>();
	const std::string dumped = input.dump(-1, ' ', false,
	    nlohmann::json::error_handler_t::replace);
	if (dumped.size() <= 80) return dumped;
	return dumped.substr(0, 77) + "...";
}

api::Permission TerminalSink::AskPermission(const std::string& tool_name,
                                             const nlohmann::json& input,
                                             std::string* denial_reason)
{
	using Permission = api::Permission;

	// The menu draws and reads the terminal, so it must run on the
	// thread that owns it. Called from the REPL thread (today's
	// synchronous turn) RunOnOwner() runs inline and this costs
	// nothing; called from a worker it hands off and blocks. Either way
	// the prompt below is reached on the owning thread. See
	// owner_relay.h.
	if (!owner_relay::IsOwnerThread()) {
		Permission  decided = Permission::Deny;
		std::string denial;
		const bool  served  = owner_relay::RunOnOwner([&]() {
			decided = AskPermission(tool_name, input, &denial);
		});
		if (!served) {
			// The session is tearing down and nobody will ever answer.
			// Deny rather than block a worker forever.
			if (denial_reason)
				*denial_reason = "session ended before " + tool_name
				               + " could be approved";
			return Permission::Deny;
		}
		if (denial_reason) *denial_reason = denial;
		return decided;
	}

	if (api::AlwaysAllowed().count(tool_name)) return Permission::Allow;
	if (!tools::RequiresPermission(tool_name, input))  return Permission::Allow;

	// Ludicrous mode: auto-approve all tools.
	if (api::g_ludicrous_mode.load()) {
		std::cout << tui::Dim("  \xE2\x9A\xA1 ludicrous: auto-approved " + tool_name) << "\n";
		return Permission::Allow;
	}

	// One-shot / piped stdin without a usable TTY.
	if (!isatty(fileno(stdin))) {
		if (api::g_allow_destructive_tools) {
			api::AlwaysAllowed().insert(tool_name);
			return Permission::Allow;
		}
		const std::string msg =
			"cannot prompt for " + tool_name + " permission: stdin is not a "
			"terminal. Re-run with -y/--yes to auto-approve destructive tools, "
			"set \"allow_destructive_tools\": true in config.json, or use "
			"-i/--interactive from a real terminal.";
		std::cerr << tui::Meta("[tool: " + tool_name + " -> denied: no TTY to prompt]") << "\n"
		          << tui::Dim("  " + msg) << "\n";
		if (denial_reason) *denial_reason = msg;
		return Permission::Deny;
	}

	// Full interactive SelectOption prompt.
	const std::string extra = tools::Preview(tool_name, input);
	int pre_lines = 0;
	if (!extra.empty()) {
		std::cout << tui::Dim(extra) << "\n";
		pre_lines = static_cast<int>(std::count(extra.begin(), extra.end(), '\n')) + 1;
	} else {
		const std::string action_line = "  \xE2\x86\x92 " + tool_name
		                              + "  " + ShortInputSummary(input);
		std::cout << tui::Meta(action_line) << "\n";
		pre_lines = 1;
	}

	const std::string file_path = input.value("path", std::string{});
	const auto slash = file_path.rfind('/');
	const std::string basename = (slash == std::string::npos)
	    ? file_path : file_path.substr(slash + 1);
	const auto prev_slash = (slash == std::string::npos || slash == 0)
	    ? std::string::npos : file_path.rfind('/', slash - 1);
	const std::string dir_scope = (!file_path.empty() && slash != std::string::npos)
	    ? file_path.substr(prev_slash == std::string::npos ? 0 : prev_slash + 1,
	                       slash - (prev_slash == std::string::npos ? 0 : prev_slash))
	    : std::string{};

	const std::string question = basename.empty()
	    ? "Do you want to proceed with " + tool_name + "?"
	    : "Do you want to make this edit to " + basename + "?";
	const std::string allow_session_label = dir_scope.empty()
	    ? "Yes, allow all " + tool_name + " this session  (shift+tab)"
	    : "Yes, allow all " + tool_name + " in " + dir_scope + " this session  (shift+tab)";
	const std::vector<std::string> choices = {
		"Yes",
		allow_session_label,
		"\xE2\x9A\xA1 Enable ludicrous mode (auto-approve all tools this session)",
		"No",
	};

	if (api::g_active_esc_guard) api::g_active_esc_guard->pause();
	repl::BlockStdin();
	tui::SuspendScrollRegion();
	const int picked = tui::SelectOption(choices, question, nullptr, pre_lines);
	tui::RestoreScrollRegion();
	if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
	repl::UnblockStdin();
	repl::RequestClearEditBuffer();
	if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
	if (api::g_active_esc_guard) api::g_active_esc_guard->resume();
	tui::PositionCursorForChat();

	if (g_interrupted && picked >= static_cast<int>(choices.size()) - 1) {
		if (denial_reason) *denial_reason = "interrupted — permission denied for " + tool_name;
		return Permission::Deny;
	}
	if (picked == -2) {
		g_cancel_retype = 1;
		g_interrupted   = 1;
		if (denial_reason) *denial_reason = "user chose to amend the prompt";
		return Permission::Deny;
	}
	// "Yes, allow all X this session"
	if (picked == 1) {
		api::AlwaysAllowed().insert(tool_name);
		return Permission::Allow;
	}
	// "⚡ Enable ludicrous mode"
	if (picked == 2) {
		api::g_ludicrous_mode.store(true);
		std::cout << tui::Yellow("\xE2\x9A\xA1 LUDICROUS MODE ENGAGED")
		          << tui::Dim(" \xe2\x80\x94 all tool permissions auto-approved") << "\n";
		return Permission::Allow;
	}
	// "Yes" (allow once)
	if (picked == 0) return Permission::Allow;
	// "No" (deny)
	if (denial_reason)
		*denial_reason = "user declined permission for " + tool_name;
	return Permission::Deny;
}
