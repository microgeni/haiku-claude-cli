#include "session.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "api.h"
#include "agents.h"
#include "cli_layout.h"
#include "input_sanitize.h"
#include "commands.h"
#include "compaction_pass.h"
#include "hooks.h"
#include "image_util.h"
#include "models.h"
#include "notify.h"
#include "owner_relay.h"
#include "path_drop.h"
#include "paths.h"
#include "prepared_compaction.h"
#include "repl.h"
#include "skills.h"
#include "stats.h"
#include "tee_sink.h"
#include "telegram.h"
#include "terminal_sink.h"
#include "tools.h"
#include "tui.h"
#include "turn_queue.h"

namespace session {

using json = nlohmann::json;

namespace {

// Break a libedit line into shell-style tokens so a drop of one or
// more paths from Tracker is correctly split. Single and double
// quotes preserve internal spaces; a literal `\` escapes the next
// char. Stops short of full shell expansion — no $VAR, no ~/, no
// globbing. Tracker drops arrive as absolute POSIX paths.
std::vector<std::string> shell_tokenize(const std::string& s) {
	std::vector<std::string> out;
	std::string cur;
	char quote = 0;
	bool in_tok = false;
	for (size_t i = 0; i < s.size(); ++i) {
		char c = s[i];
		if (quote) {
			if (c == quote) { quote = 0; }
			else            { cur += c; }
			in_tok = true;
			continue;
		}
		if (c == '"' || c == '\'') { quote = c; in_tok = true; continue; }
		if (c == '\\' && i + 1 < s.size()) {
			cur += s[++i];
			in_tok = true;
			continue;
		}
		if (std::isspace(static_cast<unsigned char>(c))) {
			if (in_tok) { out.push_back(std::move(cur)); cur.clear(); in_tok = false; }
			continue;
		}
		cur += c;
		in_tok = true;
	}
	if (in_tok) out.push_back(std::move(cur));
	return out;
}

// Echo a submitted user message into the scrollback. Under the modern
// layout this is the framed "❯ text" block; classic keeps the bare
// "you> text" prompt echo.
void echo_user_message(const std::string& line)
{
	if (!cli_layout::IsModern()) {
		std::cout << tui::UserPrompt() << line << "\n" << std::flush;
		return;
	}
	std::cout << cli_layout::TakeGap() << "\n"
	          << cli_layout::Separator(true) << "\n";
	// A multi-line message keeps its line breaks; each row is echoed
	// under the same glyph so the block reads as one message.
	std::istringstream iss(line);
	std::string        row;
	bool               first = true;
	while (std::getline(iss, row)) {
		std::cout << (first ? cli_layout::UserEcho(row)
		                    : "  " + tui::Bold(row))
		          << "\n";
		first = false;
	}
	std::cout << cli_layout::ClosingSeparator(true) << "\n" << std::flush;
}

// Current git branch for the work tree containing `dir`, or empty.
//
// Reads .git directly rather than shelling out: this runs on every
// status-bar repaint, and forking a process per repaint would be
// absurd. Handles the worktree/submodule form where .git is a file
// containing "gitdir: <path>", and falls back to a short commit hash
// when HEAD is detached.
std::string git_branch(const std::string& dir)
{
	// Walk up until a .git appears, stopping at the filesystem root.
	std::string probe = dir;
	std::string gitPath;
	for (int depth = 0; depth < 64 && !probe.empty(); ++depth) {
		struct stat st;
		const std::string candidate = probe + "/.git";
		if (::stat(candidate.c_str(), &st) == 0) { gitPath = candidate; break; }
		const auto slash = probe.rfind('/');
		if (slash == std::string::npos || slash == 0) break;
		probe.resize(slash);
	}
	if (gitPath.empty()) return {};

	// A .git *file* points at the real git dir (worktrees, submodules).
	struct stat st;
	if (::stat(gitPath.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
		std::ifstream f(gitPath);
		std::string   line;
		if (!std::getline(f, line)) return {};
		const std::string tag = "gitdir:";
		if (line.rfind(tag, 0) != 0) return {};
		std::string target = line.substr(tag.size());
		while (!target.empty() && (target.front() == ' ' || target.front() == '\t'))
			target.erase(target.begin());
		while (!target.empty() && (target.back() == '\r' || target.back() == '\n'))
			target.pop_back();
		if (target.empty()) return {};
		gitPath = target.front() == '/' ? target : probe + "/" + target;
	}

	std::ifstream head(gitPath + "/HEAD");
	std::string   line;
	if (!std::getline(head, line)) return {};
	while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
		line.pop_back();

	const std::string ref = "ref: refs/heads/";
	if (line.rfind(ref, 0) == 0) return line.substr(ref.size());
	// Detached HEAD: show an abbreviated hash.
	if (line.size() >= 7
	    && line.find_first_not_of("0123456789abcdef") == std::string::npos)
		return line.substr(0, 7);
	return {};
}

// Replace a leading $HOME with "~" so the status row spends its
// columns on the part of the path that varies.
std::string tilde_path(const std::string& dir)
{
	const char* home = ::getenv("HOME");
	if (home == nullptr || *home == '\0') return dir;
	const std::string h(home);
	if (dir == h) return "~";
	if (dir.size() > h.size() && dir.rfind(h, 0) == 0 && dir[h.size()] == '/')
		return "~" + dir.substr(h.size());
	return dir;
}

// True if `line` is a drag-and-drop from Tracker: one or more
// tokens, every one an absolute path that stat-resolves. Bare
// filenames without a leading slash are NOT treated as drops so the
// user can still type "main.cpp" as a literal question.
//
// __attribute__((noinline)): GCC 13 LTO loses track of the vector
// element pointer across inlining and emits a spurious
// -Wfree-nonheap-object. Keeping this function out-of-line gives the
// optimiser a clean boundary and silences the false positive.
__attribute__((noinline))
bool line_is_path_drop(const std::string& line,
                       std::vector<std::string>& out_abs_paths) {
	auto tokens = shell_tokenize(line);
	if (tokens.empty()) return false;
	std::vector<std::string> resolved;
	resolved.reserve(tokens.size());
	for (const auto& t : tokens) {
		if (t.empty() || t.front() != '/') return false;
		struct stat st;
		if (stat(t.c_str(), &st) != 0) return false;
		char abs[PATH_MAX];
		const char* use = realpath(t.c_str(), abs) ? abs : t.c_str();  // flawfinder: ignore
		resolved.emplace_back(use);
	}
	out_abs_paths = std::move(resolved);
	return true;
}

} // namespace

// ---------------------------------------------------------------------------
// TurnResult — outcome of one synchronous turn (see RunTurn below).
//
// The REPL now runs SendWithTools inline on the main thread: the user cannot
// type while Claude is working, which keeps the terminal state simple and
// removes an entire class of edit-buffer / stale-input bugs that the old
// type-ahead worker introduced.
// ---------------------------------------------------------------------------
struct TurnResult {
	bool            ok          = false;
	int             exitCode    = 0;
	int             inputTokens = 0;
	int             contextTokens = 0;  // last call incl. cache: context fill
	int             outputTokens= 0;
	int             cacheRead   = 0;
	int             cacheWrite  = 0;
	double          elapsed     = 0.0;
	std::string     assistantText;
	std::vector<std::string> newUrls;
	// Paths whose claude:summary BFS attribute was written during this
	// turn (via WriteAttr tool calls). Used to refresh the in-process
	// snapshot without a full filesystem walk.
	std::vector<std::string> writtenSummaryPaths;
	// When non-empty, the turn was cancelled via Ctrl+X and this is
	// the user's original input — restore it to the edit buffer.
	std::string     cancelledInput;
};

// Run one turn synchronously on the calling (main) thread. Appends the user
// message to `messages`, calls SendWithTools (which streams the reply to
// stdout when no sink is active, or to Telegram when remote control is on),
// then fills in a TurnResult. On failure `messages` is rolled back to
// `snapshot`. `userText` is the raw typed line (for Telegram preamble and
// cancel-and-retype); `apiContent` is what actually goes to the API.
//
// The caller must already hold the remote turn token (see run_turn's
// TurnScope) and must have captured `snapshot` while holding it. This
// function deliberately does not acquire it: the history critical section
// is wider than one turn — it runs from the snapshot through the rollback
// and on through the post-turn compaction splice — and a lock taken and
// dropped in here would leave both ends of that span unprotected.
static TurnResult RunTurn(const config::Auth& auth,
                          const std::string& model, int maxTokens,
                          const std::string& systemPrompt,
                          const std::string& userText,
                          json apiContent,
                          const json& snapshot,
                          json& messages,
                          const std::vector<std::string>& sessionUrls,
                          telegram::RemoteControl* remote)
{
	TurnResult result;
	const auto turn_start = std::chrono::steady_clock::now();

	const bool hasTelegram = remote && remote->Running();
	const int64_t telegramChatId = hasTelegram ? remote->PrimaryUserId() : 0;

	// Build the sink: when remote-control is active, stream the turn to
	// BOTH the terminal and the phone. Handing SendWithTools a bare
	// TelegramSink streamed only to the phone — api.cpp builds a
	// TerminalSink solely when the sink is null, so a locally-typed turn
	// printed the prompt (echoed by libedit) and then nothing, while the
	// reply arrived on Telegram alone.
	//
	// The TerminalSink is primary, so permission prompts stay at the
	// keyboard the turn was typed at. api.cpp finds it through
	// OutputSink::AsTerminalSink(), which TeeSink forwards, so the
	// spinner and the trailing-line Flush() still work through the tee.
	std::unique_ptr<telegram::TelegramSink> tg_sink;
	std::unique_ptr<TerminalSink>           term_sink;
	std::unique_ptr<TeeSink>                tee_sink;
	OutputSink* active_sink = nullptr;

	if (hasTelegram && telegramChatId != 0) {
		remote->SendPromptNotice(userText);
		tg_sink = std::make_unique<telegram::TelegramSink>(
			remote->GetClient(),
			telegramChatId,
			remote->AllowDestructive(),
			remote->AllowedToolsRef(),
			remote->PermQueueRef());
		tg_sink->BeginMessage("assistant");
		term_sink = std::make_unique<TerminalSink>();
		tee_sink  = std::make_unique<TeeSink>(term_sink.get(), tg_sink.get());
		active_sink = tee_sink.get();
	}

	messages.push_back({{"role", "user"}, {"content", std::move(apiContent)}});

	const api::SendResult api_result = api::SendWithTools(
		auth, model, maxTokens, messages, systemPrompt, active_sink);

	if (hasTelegram) {
		// Tear the tee down first: it holds non-owning pointers to both
		// sinks below and must not outlive either.
		tee_sink.reset();
		if (tg_sink) {
			tg_sink->EndMessage();
			tg_sink.reset();
		}
		term_sink.reset();
	}

	result.elapsed     = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - turn_start).count();
	result.exitCode    = api_result.exit_code;
	result.ok          = (api_result.exit_code == 0);
	result.inputTokens = api_result.input_tokens;
	result.contextTokens = api_result.context_tokens;
	result.outputTokens= api_result.output_tokens;
	result.cacheRead   = api_result.cache_read_input_tokens;
	result.cacheWrite  = api_result.cache_creation_input_tokens;
	result.assistantText = api_result.assistant_text;

	// If the turn was cancelled via Ctrl+X, record the original user
	// text so the caller can restore it to the edit buffer. Clear
	// g_cancel_retype so the next turn starts clean.
	if (g_cancel_retype) {
		result.cancelledInput = userText;
		g_cancel_retype = 0;
	}

	if (!result.ok) {
		// Roll messages back so the failed turn is not permanently in
		// the history.
		messages = snapshot;
	} else {
		for (auto& url : notify::ExtractUrls(result.assistantText)) {
			if (std::find(sessionUrls.begin(), sessionUrls.end(), url)
					== sessionUrls.end()) {
				result.newUrls.push_back(url);
			}
		}
		result.writtenSummaryPaths = api::DrainWrittenSummaryPaths();
	}

	return result;
}

std::string ComposeAttachmentPreamble(const std::vector<std::string>& paths) {
	if (paths.empty()) return {};
	std::string s = "Files attached to this session:\n";
	for (const auto& p : paths) { s += "- "; s += p; s += '\n'; }
	s += '\n';
	return s;
}

std::string FormatAttachedLine(const std::vector<std::string>& paths) {
	std::string shown;
	for (size_t i = 0; i < paths.size() && i < 3; ++i) {
		if (i > 0) shown += ", ";
		shown += paths[i];
	}
	if (paths.size() > 3) {
		shown += ", +" + std::to_string(paths.size() - 3) + " more";
	}
	return "[attached: " + shown + "]";
}

int InteractiveLoop(const config::Auth& initial_auth, const config::Config& cfg,
                    const std::string& initial_model, int max_tokens,
                    const std::string& custom_system, const json& prices, bool resume,
                    const std::string& resume_name,
                    const std::string& initial_message,
                    std::vector<std::string> initial_attachments) {
	api::InterruptGuard interrupt_guard;
	json messages = json::array();
	std::string model = initial_model;

	repl::Init(paths::ReplHistoryPath());

	commands::Load(paths::ConfigDir() + "/commands");
	skills::Load(paths::UserSkillsDir(), paths::ProjectSkillsDir());
	// Index the usage attributes once so lifecycle queries stay O(1),
	// then age skills that have gone unused. Both are cheap no-ops
	// after the first run.
	skills::EnsureUsageIndexes();
	// Sweep BEFORE marking, never after: a skill marked garbage by this
	// run is then only removed by a LATER one. That gap is the window in
	// which using the skill revives it, and it means nothing can be
	// created, marked and deleted without the user ever seeing it.
	for (const std::string& gone : skills::CollectGarbage())
		config::LogLine("skills: collected garbage skill '" + gone + "'");
	skills::ApplyLifecycle();
	// The WriteSkill tool. The GUI installs its own hook (it has a project
	// directory and a role per window); the CLI's equivalent is simpler —
	// one process, one working directory, no role — but it has to exist,
	// or the one front-end that is told to record skills has no way to do
	// it except Write, which prompts. A permission prompt arriving as the
	// user reads the answer is exactly the interruption that stopped
	// skills being written in the first place.
	tools::SetSkillHook(
		[](const std::string& name, const std::string& description,
		   const std::string& body, bool /*shared*/) -> tools::ToolResult {
			// Report the reasons rather than a bare failure: the model is
			// the author here and is the only one who can fix them.
			const std::vector<skills::Finding> findings
				= skills::Validate(name, description, body);
			if (skills::HasBlocking(findings))
				return {"error: this skill was not written:\n"
				        + skills::FormatFindings(findings), true};

			// No roles in the CLI, so every skill is shared. `shared` is
			// accepted and ignored rather than rejected: the schema is
			// shared with the GUI and a refusal would be noise.
			const std::string dir = paths::ProjectSkillsDir();
			const std::string path
				= skills::Save(dir, name, description, std::string(), body);
			if (path.empty())
				return {"error: could not write the skill to " + dir, true};

			// Reload so it is invocable in this same turn, not just after
			// a restart.
			skills::Load(paths::UserSkillsDir(), paths::ProjectSkillsDir());

			std::string msg = "Saved " + path
				+ ". It is invocable now as /" + name + ".";
			if (!findings.empty())
				msg += "\n\nWorth fixing while you still have the context:\n"
				     + skills::FormatFindings(findings);
			return {msg, false};
		});
	agents::SetProcessDefault(
		agents::Load(paths::UserAgentsDir(), paths::ProjectAgentsDir()));
	std::vector<std::string> all_slash = {
		"/help", "/clear", "/model", "/compact", "/usage",
		"/todos", "/memory", "/stats", "/skills", "/agents", "/learn",
		"/doctor",
		"/open", "/notify", "/think", "/plan", "/execute",
		"/remote-control", "/ludicrous", "/exit", "/quit",
	};
	for (const auto& c : commands::Names()) all_slash.push_back("/" + c);
	// Skills are offered under a reserved /skill- prefix, not bare, so a
	// large skill library cannot crowd the built-in commands out of the
	// '/' completion list.
	for (const auto& c : skills::Names())
		all_slash.push_back("/skill-" + c);
	repl::SetSlashCommands(all_slash);

	// Mutable copy of the initial auth so we can refresh tokens
	// in-place before each turn without touching the caller's
	// reference.
	config::Auth auth = initial_auth;

	hooks::Fire(hooks::Event::SessionStart, json::object());
	stats::RecordSession();
	config::LogLine("session start (model=" + model + ")");

	// The glyph transcript is an interactive-only affordance: it frames
	// blocks with rules and prints a row per tool call, which is helpful
	// on a terminal and noise in a pipe. tui:: stays the authoritative
	// source of colour policy; cli_layout is told, so it needs no
	// dependency on the terminal layer.
	// Which editor Ctrl+G opens. Empty falls back to $VISUAL/$EDITOR
	// and then to whatever is installed.
	repl::SetEditor(cfg.editor);

	cli_layout::SetColorEnabled(tui::ColorEnabled());
	if (isatty(STDOUT_FILENO))
		cli_layout::SetLayout(cli_layout::LayoutFromString(cfg.cli_layout));

	int turn_count         = 0;
	int session_input      = 0;
	int session_output     = 0;

	// The last turn's prompt size, which is what "context used" means:
	// the window is consumed by what we send, not by the whole session's
	// cumulative traffic. Drives the status row's gauge.
	int last_input_tokens  = 0;

	// Where the session is running, resolved once. The status row shows
	// it with the current branch; neither changes mid-session.
	std::string cwd_label;
	std::string branch_label;
	{
		char buf[PATH_MAX];
		if (::getcwd(buf, sizeof(buf)) != nullptr) {
			cwd_label    = tilde_path(buf);
			branch_label = git_branch(buf);
		}
	}

	// Live turn state for the status row, set while a turn is in flight.
	bool        turn_busy     = false;
	std::string turn_activity;
	double      turn_started   = 0.0;

	// Notification state — start from config, toggleable at runtime
	// via `/notify on|off|<seconds>`.
	bool   notify_enabled       = cfg.notify_enabled;
	double notify_min_duration  = cfg.notify_min_duration_sec;

	// Auto-compact thresholds. context_window resolves to the
	// model-specific cap on first use (handled inside the loop so
	// a `/model` swap mid-session picks up the new window).
	const double compact_auto_threshold  = cfg.compact_auto_threshold;
	const int    compact_window_override = cfg.compact_context_window;

	std::unique_ptr<telegram::RemoteControl> remote;

	// Remote-control is off by default even when telegram config is
	// present. Use /remote-control to start it explicitly.

	// Compose the status row including a green "Remote Control
	// active" right-label whenever the remote poller is running.
	// Mute state gets an appended "· muted" marker.
	auto compose_status = [&]() {
		std::string right;
		if (api::PlanModeActive()) {
			right = tui::Green("\xE2\x96\xA3 PLAN"); // ▣ PLAN
		}
		if (api::g_ludicrous_mode.load()) {
			if (!right.empty()) right += tui::Dim("  \xC2\xB7  ");
			right += tui::Yellow("\xE2\x9A\xA1 LUDICROUS");
		}
		if (remote && remote->Running()) {
			if (!right.empty()) right += tui::Dim("  \xC2\xB7  ");
			right += tui::Green("Remote Control active");
			if (telegram::g_muted.load()) {
				right += tui::Yellow(" \xC2\xB7 muted");
			}
		}

		if (!cli_layout::IsModern()) {
			// The classic row has no segments, so the queued-message
			// count rides at the front of the right-hand label. Without
			// it the input row simply emptied on Enter and nothing said
			// the message had been kept.
			const std::size_t queued = turn_queue::QueuedCount();
			if (queued > 0) {
				const std::string label =
					tui::Bold(std::to_string(queued) + " queued");
				right = right.empty()
					? label : label + tui::Dim("  \xC2\xB7  ") + right;
			}
			return models::FormatStatusRow(model, turn_count, session_input,
									 session_output, max_tokens, right);
		}

		cli_layout::StatusInfo info;
		info.model         = model;
		info.turnCount     = turn_count;
		info.sessionInput  = session_input;
		info.sessionOutput = session_output;
		info.contextTokens = last_input_tokens;
		info.contextWindow = models::DetectContextWindow(model, compact_window_override);
		info.cwd           = cwd_label;
		info.gitBranch     = branch_label;
		info.badges        = right;
		info.busy          = turn_busy;
		info.activity      = turn_activity;
		// Shows the keystrokes are landing while a turn is in flight.
		info.draft         = turn_busy ? turn_queue::Draft() : std::string{};
		info.queued        = turn_queue::QueuedCount();
		if (turn_busy && turn_started > 0.0) {
			info.elapsed = std::chrono::duration<double>(
				std::chrono::steady_clock::now().time_since_epoch()).count()
				- turn_started;
		}
		return cli_layout::StatusRow(info, tui::TerminalWidth());
	};

	// This thread owns the terminal for the life of the session: it is
	// the only tty reader, and anything a worker needs done here is
	// posted back through owner_relay (see owner_relay.h).
	owner_relay::Reset();
	owner_relay::SetOwnerThread();
	// Posting work must kick this thread out of poll(), or it would sit
	// blocked in readline() until the next keystroke.
	owner_relay::SetPostNotifier([]() { repl::WakeReadMessage(); });


	// The fixed frame repaints row N-2 on every status update; this is
	// how it learns there is a live draft to redraw there rather than
	// blank. Reports false between turns, when libedit owns the row.
	tui::SetDraftProvider([](std::string& prompt, std::string& text,
	                         std::size_t& cursor) {
		if (!turn_queue::Active()) return false;
		prompt = tui::UserPrompt();
		text   = turn_queue::Draft();
		cursor = turn_queue::DraftCursor();
		return true;
	});

	// Let the streaming path refresh the row mid-turn (queued draft),
	// and the Esc guard's thread refresh it the moment a message is
	// queued. That second caller is why nothing compose_status() reads
	// may be written while a turn is in flight: run_turn sets the busy
	// fields before RunTurn() and the counters after it, when no guard
	// thread exists.
	tui::SetStatusRecomposeHook([&]() { tui::SetStatusBar(compose_status()); });

	// Install the fixed-bottom status frame first. This clears the
	// terminal so output from any prior session in the same window
	// doesn't bleed into the new session's scroll area.
	tui::InstallStatusBar(compose_status());
	struct StatusFrameGuard {
		~StatusFrameGuard() {
			// Drop the hook before compose_status()'s captured locals die.
			tui::SetStatusRecomposeHook(nullptr);
			tui::SetDraftProvider(nullptr);
			// Release any worker still waiting on the relay, or it would
			// block forever on a main thread that has stopped serving.
			owner_relay::Shutdown();
			// Disable bracketed paste and drain stale input BEFORE
			// resetting the scroll region so the terminal is in a clean
			// state when the shell takes over.
			repl::Deinit();
			tui::TeardownStatusBar();
		}
	} status_frame_guard;

	// Welcome text and optional resume header appear inside the
	// newly-cleared scroll region.
	if (resume) {
		if (auto loaded = config::LoadHistory(resume_name); loaded && loaded->is_array()) {
			messages = *loaded;
			const std::string hist_path = resume_name.empty()
				? paths::HistoryPath()
				: paths::NamedHistoryPath(resume_name);
			std::cout << tui::Meta("[resumed " + std::to_string(messages.size())
								   + " messages from " + hist_path + "]")
					  << "\n";
		} else {
			const std::string hist_path = resume_name.empty()
				? paths::HistoryPath()
				: paths::NamedHistoryPath(resume_name);
			std::cout << tui::Meta("[no prior session to resume at " + hist_path + "]")
					  << "\n";
		}
	}

	// ASCII art logo — "Claude" lettering in block chars.
	if (tui::ColorEnabled()) {
		#define O "\x1b[38;2;255;138;24m"
		#define R "\x1b[0m"
		std::cout
		<< O "  ▄▄▄▄ ▄▄                              " R "\n"
		<< O "██      ██                ██        "  R "\n"
		<< O "██      ██ ▄▀▀█▄ ██ ██ ▄████ ▄█▀█▄  "  R "\n"
		<< O "██      ██ ▄█▀██ ██ ██ ██ ██ ██▄█▀   "  R "\n"
		<< O "▀█████ ▄██▄▀█▄██▄▀██▀█▄█▀███▄▀█▄▄▄   "  R "\n"
		<< "\n";
		#undef O
		#undef R
	}

	std::cout << tui::Bold("Claude CLI interactive mode") << tui::Dim(" (model: " + model + ")") << ".\n"
			  << tui::Dim("Type /help for commands, /quit or Ctrl+D to leave.") << "\n"
			  << tui::Dim("Multi-line input: Ctrl+J or \\ + Enter.") << "\n"
			  << tui::Dim("Ctrl+G edits the current line in $EDITOR.") << "\n"
			  << tui::Dim("While Claude works the prompt stays live - type and "
			              "press Enter to queue a follow-up.") << "\n\n";

	// Drain any bytes the terminal sent in response to our init
	// sequences (bracketed-paste enable, DECSTBM scroll-region setup,
	// etc.) before handing stdin to readline.  Without this drain,
	// bracketed_getc mis-parses the unsolicited escape sequences and
	// effectively swallows the user's first Enter keypress, requiring
	// two Enters to submit the first prompt.
	repl::DrainStaleInput();

	std::string pending = initial_message;

	// Paths announced to Claude on the next outgoing user turn.
	std::vector<std::string> pending_paths = std::move(initial_attachments);

	// Base64 `image` content blocks for dropped/attached image files,
	// sent as a content array on the next outgoing turn. Kept separate
	// from pending_paths (which are text-file references in a preamble).
	std::vector<json> pending_images;

	// URLs seen in assistant replies so far this session. Populated
	// after each turn by notify::ExtractUrls; consumed by `/open`.
	std::vector<std::string> session_urls;

	// Prepared-compaction state. Declared at file scope (see PrepareState)
	// and held behind a shared_ptr because the background pass is detached:
	// the session loop can return (/exit, EOF, an error) while a pass is
	// still in flight, and a thread writing into InteractiveLoop's stack
	// frame after that would be a use-after-free. Shared ownership means the
	// state outlives whichever of the two finishes last, and an abandoned
	// pass simply drops its result on the floor.
	auto prep = compaction_pass::MakeState();

	// Helper: run one turn synchronously and do all post-turn
	// bookkeeping. Blocks until SendWithTools returns; the user cannot
	// type while it runs. Returns false if the session should exit
	// (currently always true — turns never request exit).
	auto run_turn = [&](const std::string& line,
	                    json api_content,
	                    std::string system_for_turn) -> bool {
		// Take the remote turn token for the WHOLE of this lambda, and
		// capture the pre-turn snapshot under it.
		//
		// The Telegram worker appends each completed remote exchange
		// straight into `messages` (SetSharedHistoryAppender), so this
		// session has two writers. Everything below touches the history:
		// the snapshot, the turn's own appends, the rollback on failure,
		// and the auto-compaction splice that replaces the array
		// wholesale. All of it has to be one critical section.
		//
		// Previously only SendWithTools was covered. The snapshot was
		// taken before the token was held and the rollback ran after it
		// was dropped, so a remote exchange landing in either gap was
		// read mid-append (undefined) and then erased by `messages =
		// snapshot` — a failed local turn silently deleted a Telegram
		// exchange. The compaction splice had no protection at all.
		//
		// The token is held across the API call either way, so this
		// widens no wait that was not already there: a remote turn
		// already queued behind a local one.
		telegram::RemoteControl::TurnScope turn_scope(
			(remote && remote->Running()) ? remote.get() : nullptr);
		const json snapshot = messages;

		// Status hint while the turn is in flight (Ctrl+X to amend).
		turn_busy     = true;
		turn_activity = "working";
		turn_started  = std::chrono::duration<double>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		// Collect anything typed while the turn runs; Enter or Tab queues
		// it as the next message (see turn_queue.h). Opened before the
		// status repaint below so that a draft carried over from the
		// previous turn is drawn on the input row straight away.
		turn_queue::Begin();

		// The collector stays open until this lambda returns, not just
		// until the turn itself does, and closes the same way on every
		// exit.
		//
		// What is typed while the bookkeeping below runs (history save,
		// hooks, a synchronous compaction) is still the user's next
		// message. Nothing reads the tty during that stretch, so the
		// keys are taken from it at the end and fed to the draft, where
		// this used to flush them. Terminal reports are stripped first:
		// discarding those was the flush's real job.
		//
		// The draft itself is then left in turn_queue for the loop to
		// put back into the prompt. Clearing it here is what lost a
		// sentence being typed when a turn happened to finish.
		struct LivePromptScope {
			bool dropDraft = false;
			~LivePromptScope() {
				const std::string late = input_sanitize::StripTerminalReports(
					repl::TakePendingInput());
				for (const char byte : late) turn_queue::Feed(byte);
				turn_queue::End();
				if (dropDraft) {
					std::string discard;
					turn_queue::TakeDraft(discard);
				}
				// The live prompt's row belongs to libedit again.
				tui::RepaintInputRow("");
			}
		} live_prompt;

		tui::SetStatusBar(compose_status());

		// Reset the per-turn tool counters the footer summarises.
		cli_layout::BeginTurn();

		TurnResult result = RunTurn(auth, model, max_tokens,
		                            std::move(system_for_turn),
		                            line, std::move(api_content),
		                            snapshot, messages, session_urls,
		                            remote.get());

		// Restore normal status bar.
		turn_busy     = false;
		turn_activity.clear();
		turn_started  = 0.0;
		if (const int t = result.contextTokens > 0 ? result.contextTokens : result.inputTokens; t > 0) last_input_tokens = t;
		tui::SetStatusBar(compose_status());

		if (!result.ok) {
			if (!result.cancelledInput.empty()) {
				// Ctrl+X asks for the cancelled prompt back to amend.
				// It takes the row; a follow-up drafted meanwhile was
				// written for a turn that is now not happening.
				live_prompt.dropDraft = true;
				repl::RemoveLastRecord();
				repl::RestoreInput(result.cancelledInput);
			}
			return true; // session continues
		}

		++turn_count;
		// The dim rule closing the turn: elapsed, what the turn did,
		// and the wall clock.
		if (cli_layout::IsModern()) {
			std::cout << cli_layout::TurnFooter(result.elapsed) << "\n" << std::flush;
		}
		session_input  += result.inputTokens;
		session_output += result.outputTokens;
		stats::RecordTurn(result.inputTokens, result.outputTokens,
						  result.cacheRead, result.cacheWrite);

		for (auto& url : result.newUrls)
			session_urls.push_back(std::move(url));

		if (!result.writtenSummaryPaths.empty())
			config::RefreshSummarySnapshot(result.writtenSummaryPaths);

		if (notify_enabled && result.elapsed >= notify_min_duration) {
			notify::Send(
				notify::PickPlayfulTitle(result.elapsed),
				notify::FirstSentence(result.assistantText, 120));
		}

		if (compact_auto_threshold > 0.0) {
			const int window  = models::DetectContextWindow(model, compact_window_override);
			const int ctx_tokens = result.contextTokens > 0
				? result.contextTokens : result.inputTokens;
			const int trigger = static_cast<int>(window * compact_auto_threshold);
			if (ctx_tokens >= trigger) {
				// A background pass may already hold a usable summary, in
				// which case compacting costs no model call and no wait.
				const bool spliced = compaction_pass::TryApply(*prep, messages);
				if (spliced) {
					char note[176];
					std::snprintf(note, sizeof(note),
						"[auto-compact: context at %d%% (%d / %d tokens) — "
						"used prepared summary]",
						(ctx_tokens * 100) / window,
						ctx_tokens, window);
					std::cout << tui::Meta(note) << "\n";
					// Same persistence the synchronous path does, so a
					// later --resume loads the pruned state either way.
					config::SaveHistory(messages, model, resume_name);
					tui::SetStatusBar(compose_status());
				} else {
					// The synchronous path replaces the whole history, so
					// any pass still in flight is about to be describing a
					// conversation that no longer exists. Drop what we hold
					// now; the in-flight one is rejected on fingerprint.
					compaction_pass::Discard(*prep);
					char note[160];
					std::snprintf(note, sizeof(note),
						"[auto-compact: context at %d%% (%d / %d tokens) — compacting now]",
						(ctx_tokens * 100) / window,
						ctx_tokens, window);
					std::cout << tui::Meta(note) << "\n";
					commands::LoopCtx ac_ctx{auth, max_tokens, custom_system, prices, model,
					                         turn_count, session_input, session_output, messages,
					                         session_urls, notify_enabled, notify_min_duration,
					                         [&]() { tui::SetStatusBar(compose_status()); }};
					ac_ctx.auto_compact          = true;
					ac_ctx.resume_name           = resume_name;
					ac_ctx.compact_auto_threshold  = compact_auto_threshold;
					ac_ctx.compact_window_override = compact_window_override;
					std::string dummy;
					commands::Dispatch("/compact", ac_ctx, dummy);
				}
			} else if (prepared_compaction::InPrepareBand(
						   ctx_tokens, window, compact_auto_threshold)) {
				compaction_pass::Start(prep, messages, auth, model, max_tokens,
				                       config::ComposeSystem(custom_system));
			}
		}

		config::LogLine("turn " + std::to_string(turn_count)
				 + " model=" + model
				 + " in=" + std::to_string(result.inputTokens)
				 + " out=" + std::to_string(result.outputTokens)
				 + " cache_r=" + std::to_string(result.cacheRead)
				 + " cache_w=" + std::to_string(result.cacheWrite));

		tui::SetStatusBar(compose_status());

		config::SaveHistory(messages, model, resume_name);
		hooks::Fire(hooks::Event::Stop, json{{"assistant_text", result.assistantText}});
		// Keystrokes still waiting on the tty are collected, not
		// discarded, as live_prompt goes out of scope.
		return true;
	};

	while (true) {
		// Resize events rebuild the scroll region and redraw the
		// fixed rows so the frame stays correct after the user
		// drags the terminal window.
		if (tui::ConsumeResizePending()) {
			tui::RedrawStatusBar();
		}
		tui::ShowCursor();
		tui::PositionCursorForInput();

		// A draft typed during the last turn and completed with Tab
		// becomes the next message, exactly as if it had been typed at
		// the prompt. Goes through `pending` so it takes the same echo
		// and dispatch path as real input.
		if (pending.empty()) {
			std::string queued;
			if (turn_queue::TakeQueued(queued) && !queued.empty()) {
				pending = std::move(queued);
				const std::size_t left = turn_queue::QueuedCount();
				// The count in the status row has just changed. A turn
				// repaints it on its way in, but a queued slash command
				// runs no turn and would leave "1 queued" standing over
				// an empty queue.
				tui::SetStatusBar(compose_status());
				// Park in the scroll region first. The cursor is on the
				// fixed input row at this point, and a notice written
				// there is erased by the next repaint: it was emitted
				// and never seen. Flushed, because the row is cleared
				// below with a direct write that would otherwise
				// overtake it.
				tui::PositionCursorForChat();
				std::cout << tui::Meta(left > 0
					? "[queued while busy; " + std::to_string(left) + " more]"
					: "[queued while busy]") << "\n" << std::flush;
			}
		}

		std::string line;

		if (!pending.empty()) {
			line    = std::move(pending);
			pending.clear();
			tui::ClearInputRow();
			tui::PositionCursorForChat();
			echo_user_message(line);
			tui::PositionCursorForChat();
		} else {
			// libedit draws the prompt at the fixed input row N-2
			// (outside the scroll region). On Enter libedit moves the
			// cursor down but does NOT trigger a DECSTBM scroll (N-2
			// is outside the scroll region). "> hi" stays at N-2.
			//
			// Whatever was being typed into the live prompt when the
			// last turn ended carries on here. (When a queued message
			// starts the next turn instead, the draft stays where it
			// is and that turn's live prompt shows it.)
			{
				std::string carried;
				if (turn_queue::TakeDraft(carried))
					repl::RestoreInput(carried);
			}
			if (!repl::ReadMessage(tui::UserPrompt(),
									tui::ContinuationPrompt(),
									line)) {
				tui::ClearInputRow();
				// EOF / Ctrl+D — leave the loop.
				break;
			}
			tui::ClearInputRow();
			// Trim trailing whitespace/control chars before the empty
			// check.
			while (!line.empty() && (line.back() == '\r' || line.back() == '\n'
									|| line.back() == ' ' || line.back() == '\t')) {
				line.pop_back();
			}
			// Don't echo or dispatch an empty line — just loop back.
			if (line.empty()) continue;
			tui::PositionCursorForChat();
			echo_user_message(line);
			tui::PositionCursorForChat();
		}

		// Trim trailing whitespace from the pending path. The ReadMessage
		// path trims inline above; this handles the !pending.empty() branch.
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n'
								|| line.back() == ' ' || line.back() == '\t')) {
			line.pop_back();
		}
		if (line.empty()) continue;

		// Drag-and-drop from Tracker: if libedit hands back a line
		// that's purely one-or-more absolute paths that all exist on
		// disk, treat it as an attachment event rather than a prompt.
		// A path followed by free text attaches *and* asks the question.
		{
			// Attach `paths`, announcing what was taken on.
			auto attach_paths = [&](const std::vector<std::string>& paths) {
				std::vector<std::string> announced;
				for (const auto& p : paths) {
					const std::string mt = image::MediaTypeForPath(p);
					if (!mt.empty()) {
						// Image file → base64 `image` content block. Cap at
						// 5 MB (Anthropic's per-image limit) to avoid sending
						// something the API will reject.
						std::ifstream f(p, std::ios::binary);
						std::string raw((std::istreambuf_iterator<char>(f)),
						                 std::istreambuf_iterator<char>());
						if (!raw.empty() && raw.size() <= 5 * 1024 * 1024) {
							pending_images.push_back(image::ImageBlock(mt, raw));
							announced.push_back(p + " (image)");
						} else if (raw.size() > 5 * 1024 * 1024) {
							std::cout << tui::Meta("[skipped " + p
								+ ": image exceeds 5 MB]") << "\n";
						} else {
							std::cout << tui::Meta("[skipped " + p
								+ ": could not read]") << "\n";
						}
					} else {
						pending_paths.push_back(p);
						announced.push_back(p);
					}
				}
				if (!announced.empty())
					std::cout << tui::Meta(FormatAttachedLine(announced)) << "\n";
			};

			std::vector<std::string> dropped;
			if (line_is_path_drop(line, dropped)) {
				attach_paths(dropped);
				continue;
			}

			// Path(s) followed by a question: attach, then carry on and
			// send the remaining text as the turn.
			std::string remainder;
			if (path_drop::SplitLeadingPaths(line, dropped, remainder)
			    && !remainder.empty()) {
				attach_paths(dropped);
				line = remainder;
				// Re-echo: what the user is actually asking is the
				// remainder, not the path they dragged in.
				tui::PositionCursorForChat();
				echo_user_message(line);
				tui::PositionCursorForChat();
			}
		}

		bool recordedBySlashCmd = false;
		if (!line.empty() && line.front() == '/') {
			// /remote-control toggles the background Telegram
			// poller. commands::Dispatch doesn't know about it
			// because the REPL owns the lifecycle directly.
			auto starts_with = [](const std::string& s, const char* prefix) {
				const size_t n = std::strlen(prefix);
				return s.size() >= n && s.compare(0, n, prefix) == 0;
			};
			if (starts_with(line, "/remote-control")) {
				std::string arg;
				if (line.size() > std::strlen("/remote-control")) {
					arg = line.substr(std::strlen("/remote-control"));
					size_t a = 0, b = arg.size();
					while (a < b && (arg[a] == ' ' || arg[a] == '\t')) ++a;
					while (b > a && (arg[b - 1] == ' ' || arg[b - 1] == '\t')) --b;
					arg = arg.substr(a, b - a);
				}
				config::LogLine("slash remote-control arg='" + arg + "'");

				const bool currently_running = remote && remote->Running();
				const bool want_off = (arg == "off")
					|| (arg.empty() && currently_running);
				const bool want_on  = (arg == "on")
					|| (arg.empty() && !currently_running);

				if (want_off) {
					if (currently_running) {
						remote->Stop();
						std::cout << tui::Meta("[remote control: telegram poller stopped]") << "\n";
						config::LogLine("remote control stopped from /remote-control" +
								 (arg.empty() ? std::string(" (toggle)") : std::string(" off")));
						tui::SetStatusBar(compose_status());
					} else {
						std::cout << tui::Meta("[remote control is not active]") << "\n";
					}
				} else if (want_on) {
					if (currently_running) {
						std::cout << tui::Meta("[remote control already active]") << "\n";
					} else {
						std::string why;
						if (!telegram::RemoteControl::ConfigIsValid(cfg, &why)) {
							std::cout << tui::Meta("[remote control: " + why + "]") << "\n"
									  << tui::Dim("  Add a 'telegram' block to config.json with\n"
												  "  bot_token and allowed_user_ids.\n"
												  "  See the Telegram setup section in README.md.") << "\n";
							config::LogLine("remote control config invalid: " + why);
						} else {
							try {
								if (!remote) {
									remote = std::make_unique<telegram::RemoteControl>(
										cfg,
										[&auth]{ return auth; },
										custom_system);
								}
								if (remote->Start()) {
									std::cout << tui::Meta("[remote control: telegram poller started]") << "\n";
									config::LogLine("remote control started from /remote-control");
									tui::SetStatusBar(compose_status());
									// Share a read-only snapshot of the local
									// messages array with the Telegram bridge so
									// Claude sees both sides of the conversation
									// on every remote turn (ping-pong fix).
									remote->SetSharedHistory([&messages]() -> json {
										return messages;
									});
									// Write-back: append each completed Telegram
									// turn (user + assistant) into the local REPL
									// messages[] so the exchange appears in the
									// scroll history and is saved to history.json.
									//
									// Also mirrors the reply into the terminal.
									// Without this the local screen showed the
									// remote prompt and a bare "claude> " with
									// nothing under it: the turn's output went
									// only to TelegramSink, so the history was in
									// sync but the display was not.
									//
									// Rendering the finished text (rather than
									// streaming it) is deliberate, and matches
									// what the GUI does over MSG_REMOTE_APPEND.
									// The alternative — handing ProcessUpdate a
									// local mirror sink to tee into — would
									// stream into the terminal from the Telegram
									// worker thread, interleaving with whatever
									// the main thread is drawing. (The TeeSink
									// itself is no longer the obstacle: it now
									// forwards AsTerminalSink(), which is what
									// lets a locally-typed turn in RunTurn tee
									// to both surfaces.)
									//
									// This runs on the Telegram worker thread,
									// inside ProcessUpdate's CursorGuard, and
									// under the turn token — so the mutation of
									// messages[] below is exclusive with the
									// local side's own history critical section
									// (see run_turn's TurnScope).
									//
									// ProcessUpdate re-parks the cursor with
									// PositionCursorForChat() immediately before
									// calling this. That is load-bearing: the
									// guard's preamble parks it, but the turn
									// then runs and api.cpp's Esc guard leaves
									// the cursor on the fixed input row, where
									// anything written is repainted over
									// milliseconds later. OutputLock keeps the
									// write from interleaving with a status-bar
									// repaint on the main thread.
									remote->SetSharedHistoryAppender(
										[&messages, &model, &resume_name](json user_msg, json asst_msg) {
											const std::string reply =
												asst_msg.value("content", std::string{});
											if (!reply.empty()) {
												const tui::OutputLock lock;
												tui::MarkdownRenderer renderer;
												renderer.Write(reply);
												renderer.Flush();
												std::cout << "\n" << std::flush;
											}
											messages.push_back(std::move(user_msg));
											messages.push_back(std::move(asst_msg));
											config::SaveHistory(messages, model, resume_name);
										});
								} else {
									std::cout << tui::Meta("[remote control: Start() returned false — already running?]") << "\n";
								}
							} catch (const std::exception& e) {
								std::cout << tui::Meta(std::string("[remote control error: ") + e.what() + "]") << "\n";
								config::LogLine(std::string("remote control construction failed: ") + e.what());
							}
						}
					}
				} else {
					std::cout << tui::Meta("[remote control: unknown argument '" + arg
										   + "' — use /remote-control, /remote-control on, or /remote-control off]") << "\n";
				}
				repl::Record(line);
				continue;
			}

			commands::LoopCtx ctx{auth, max_tokens, custom_system, prices, model,
			                     turn_count, session_input, session_output, messages,
			                     session_urls, notify_enabled, notify_min_duration,
			                     [&]() { tui::SetStatusBar(compose_status()); }};
			ctx.resume_name             = resume_name;
			ctx.compact_auto_threshold  = compact_auto_threshold;
			ctx.compact_window_override = compact_window_override;
			std::string expanded;
			const commands::SlashAction action = commands::Dispatch(line, ctx, expanded);
			repl::Record(line);
			recordedBySlashCmd = true;
			if (action == commands::SlashAction::Quit) break;
			if (action == commands::SlashAction::Continue) continue;
			if (action == commands::SlashAction::Passthrough) {
				// Custom command resolved to a prompt; fall through
				// with the expanded text as the actual user message.
				line = std::move(expanded);
			}
		}

		if (!recordedBySlashCmd) repl::Record(line);

		if (hooks::Fire(hooks::Event::UserPromptSubmit, json{{"prompt", line}}) == hooks::Outcome::Block) {
			std::cout << tui::Meta("[hook blocked prompt]") << "\n";
			continue;
		}

		// Compose the outgoing API content. Text-file attachments become a
		// preamble prepended to the typed text. Image attachments make the
		// content a block array: [ {text}, {image}, {image}, … ]. The replay
		// and hooks payload keep only the user's actual typed text.
		std::string text_content = line;
		if (!pending_paths.empty()) {
			text_content = ComposeAttachmentPreamble(pending_paths) + text_content;
			pending_paths.clear();
		}
		json api_content;
		if (pending_images.empty()) {
			api_content = text_content;
		} else {
			api_content = json::array();
			// Skip an empty text block (e.g. an image attached with no typed
			// text) — the API rejects whitespace-only text content blocks.
			if (text_content.find_first_not_of(" \t\r\n\f\v") != std::string::npos)
				api_content.push_back({{"type", "text"}, {"text", text_content}});
			for (auto& blk : pending_images)
				api_content.push_back(std::move(blk));
			pending_images.clear();
		}
		const std::string system_for_turn = config::ComposeSystem(custom_system);
		// Refresh the OAuth token if it's about to expire so
		// long-running REPL sessions don't fail mid-conversation.
		auth = config::ResolveAuth();
		if (auth.kind == config::AuthKind::None) {
			std::cout << "\n" << tui::Meta("[error: authentication expired — run /exit and `claude login`]") << "\n";
			continue;
		}

		run_turn(line, std::move(api_content), system_for_turn);
	}
	return 0;
}

} // namespace session
