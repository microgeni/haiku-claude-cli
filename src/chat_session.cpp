// chat_session.cpp — one conversation: settings, history, worker thread.
//
// Extracted from chat_window.cpp (phase 1 of docs/TABS_PLAN.md). The logic
// is unchanged; only its home is. Anything that touches a BView stayed
// behind in the window — this file must never include a view header.

#include "chat_session.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <set>
#include <utility>

#include <OS.h>

#include "agents.h"
#include "api.h"
#include "board.h"
#include "reports.h"
#include "schedule.h"
#include "config.h"
#include "gui_messages.h"
#include "gui_sink.h"
#include "history_util.h"
#include "learn.h"
#include "models.h"
#include "paths.h"
#include "session_store.h"
#include "team.h"
#include <unistd.h>
#include "skills.h"
#include "subagent.h"
#include "tee_sink.h"
#include "telegram.h"
#include "tools.h"

namespace {

// Every live session, for Ask and the board (see ChatSession::ClaimLive).
std::mutex                g_liveMutex;
std::vector<ChatSession*> g_live;

// The session whose turn is running on this thread. Set by the worker
// for a normal turn and by RunDelegatedTurn for a delegated one, so a
// nested Ask knows who is asking and cannot ask itself.
thread_local ChatSession* tl_current = nullptr;

// Names of the people on the current delegation chain on this thread —
// asker, their askee, and so on — for the cycle and depth guards.
thread_local std::vector<std::string> tl_chain;
const size_t kMaxAskDepth = 3;

struct ScopedCurrent {
	ChatSession* prev;
	explicit ScopedCurrent(ChatSession* s) : prev(tl_current) { tl_current = s; }
	~ScopedCurrent() { tl_current = prev; }
};

// The sink for a delegated turn: permission prompts, choices and tool
// status go to the target's tab as usual, so the user sees what the
// colleague is doing and can answer for them; the assistant text does
// NOT stream, because the finished exchange is rendered afterwards via
// MSG_REMOTE_APPEND and would otherwise appear twice.
class DelegateSink : public gui::GuiSink {
public:
	DelegateSink(BMessenger target, const std::string& taskPath,
	             BMessenger progressTarget)
		:
		gui::GuiSink(target),
		fTaskPath(taskPath),
		fProgressTarget(progressTarget) {}

	void BeginMessage(const std::string&) override {}
	void AppendText(const std::string&) override {}
	void EndMessage() override {}
	void OnText(const std::string&) override {}
	void OnThinking(const std::string&) override {}
	void SetStatus(sink::StatusKind) override {}

	// Passed through, then counted. The tool log in the colleague's tab is
	// the one thing that does stream during a delegated turn, and the
	// running count is what lets the board card say more than "running".
	void ToolFinished(const std::string& name, bool ok,
	                  const std::string& detail) override
	{
		gui::GuiSink::ToolFinished(name, ok, detail);
		if (fTaskPath.empty() || !fProgressTarget.IsValid()) return;
		++fTools;
		BMessage progress(gui::MSG_TASK_PROGRESS);
		progress.AddString("path",  fTaskPath.c_str());
		progress.AddInt32 ("tools", fTools);
		fProgressTarget.SendMessage(&progress);
	}

private:
	std::string fTaskPath;        // empty = not a board task
	BMessenger  fProgressTarget;  // the window that owns the board
	int32       fTools = 0;
};

} // namespace


ChatSession::ChatSession(const config::Auth& auth, const std::string& model,
                         int maxTokens, const std::string& systemPrompt,
                         const std::string& workingDir)
	:
	fAuth(auth),
	fModel(model),
	fConfigModel(model),
	fMaxTokens(maxTokens),
	fSystemPrompt(systemPrompt),
	fWorkingDir(workingDir),
	fMessages(nlohmann::json::array()),
	fWorkerMessages(nlohmann::json::array())
{
	std::lock_guard<std::mutex> lock(g_liveMutex);
	g_live.push_back(this);
}


ChatSession::~ChatSession()
{
	{
		std::lock_guard<std::mutex> lock(g_liveMutex);
		g_live.erase(std::remove(g_live.begin(), g_live.end(), this),
		             g_live.end());
	}
	Unregister();

	// Defensive: the owning view is expected to have called Join() already.
	// Never detach — that would leave the worker racing on a freed sink.
	if (fWorker.joinable()) {
		fCancel.store(true, std::memory_order_relaxed);
		// As Join(): a worker parked on an unanswered prompt cannot see
		// the cancel flag, so release it first or this join never returns.
		if (fSink != nullptr) fSink->ReleasePending();
		fWorker.join();
	}
	// As Join(): only the owned heap sink is ours to free.
	delete fOwnedSink;
}


// ─────────────────────────────────────────────────────────────────────────
// Event target
// ─────────────────────────────────────────────────────────────────────────

void
ChatSession::SetTarget(const BMessenger& target)
{
	std::lock_guard<std::mutex> lock(fTargetMutex);
	fTarget = target;
}


BMessenger
ChatSession::Target() const
{
	std::lock_guard<std::mutex> lock(fTargetMutex);
	return fTarget;
}


// ─────────────────────────────────────────────────────────────────────────
// Settings
// ─────────────────────────────────────────────────────────────────────────

session::SessionSettings
ChatSession::Settings() const
{
	session::SessionSettings s;
	s.model        = fModel;
	s.systemPrompt = fSystemPrompt;
	s.workingDir   = fWorkingDir;
	s.projectDir   = fProjectDir;
	s.role         = Role();
	s.person       = Person();
	s.maxTokens    = fMaxTokens;
	return s;
}


void
ChatSession::ApplySettings(const session::SessionSettings& s)
{
	if (!s.model.empty())        fModel        = s.model;
	if (!s.systemPrompt.empty()) fSystemPrompt = s.systemPrompt;
	if (!s.workingDir.empty())   fWorkingDir   = s.workingDir;
	// Role is applied unconditionally: an empty saved role means the
	// conversation is unassigned, which must not be masked by whatever
	// role the tab happened to inherit before the file was loaded.
	{
		std::lock_guard<std::mutex> lock(fIdentityMutex);
		fRole   = s.role;
		fPerson = s.person;
	}
	if (s.maxTokens > 0)         fMaxTokens    = s.maxTokens;
}


std::string
ChatSession::Label() const
{
	// A person is labelled by who they are, not what was last discussed:
	// the tab strip is narrow and the name is what tells two developers
	// apart. The topic still shows in the tree row beside the name.
	const std::string person = Person();
	if (!person.empty()) return person;
	if (!fConvTopic.empty()) return fConvTopic;
	return "GUI session " + std::to_string(fRegistrySessionId);
}


void
ChatSession::AddTokens(int in, int out)
{
	fInputTokens  += in;
	fOutputTokens += out;
}


void
ChatSession::ResetTokens()
{
	fInputTokens  = 0;
	fOutputTokens = 0;
}


void
ChatSession::Reset()
{
	{
		std::lock_guard<std::mutex> lock(fMessagesMutex);
		fMessages = nlohmann::json::array();
	}
	fWorkerMessages = nlohmann::json::array();
	fConvTopic.clear();
	SetSessionPath(std::string());
	fPendingImages.clear();
	fPendingUserText.clear();
	fPendingAssistantText.clear();
	fTurnCount = 0;
	ResetTokens();
	ClearPendingFlags();
}


void
ChatSession::ClearPendingFlags()
{
	fCompactPending = false;
	fLearnPending   = false;
	fTooLong        = false;
	fRetryMessage   = nullptr;
}


// ─────────────────────────────────────────────────────────────────────────
// Turn lifecycle
// ─────────────────────────────────────────────────────────────────────────

// A normal user turn. Seeds the worker-owned array from canonical history
// and appends this turn's user message — plain text, or a multimodal block
// array when images were dropped.
void
ChatSession::StartTurn(const std::string& userTextIn)
{
	// Board deliveries ride in ahead of the user's text so the person
	// learns of finished work at the natural moment — when they next
	// speak — rather than being interrupted mid-thought.
	std::string userText = userTextIn;
	if (!fNotes.empty()) {
		std::string block = "(Board updates since you last spoke:)\n";
		for (const std::string& n : fNotes) block += "- " + n + "\n";
		userText = block + "\n" + userTextIn;
		fNotes.clear();
	}

	fPendingUserText.clear();
	fPendingAssistantText.clear();
	fPendingUserText = userText;

	if (fConvTopic.empty()) {
		fConvTopic = userText.size() > 60
			? userText.substr(0, 57) + "\xE2\x80\xA6"
			: userText;
	}

	fWorkerMessages = fMessages;
	if (fPendingImages.empty()) {
		fWorkerMessages.push_back({{"role", "user"}, {"content", userText}});
	} else {
		// Multimodal turn — text block first, then one `image` block per
		// dropped image (base64 source).
		nlohmann::json content = nlohmann::json::array();
		if (userText.find_first_not_of(" \t\r\n\f\v") != std::string::npos)
			content.push_back({{"type", "text"}, {"text", userText}});
		for (const auto& [mediaType, b64] : fPendingImages) {
			content.push_back({
				{"type", "image"},
				{"source", {
					{"type",       "base64"},
					{"media_type", mediaType},
					{"data",       b64},
				}},
			});
		}
		fWorkerMessages.push_back({{"role", "user"}, {"content", content}});
		fPendingImages.clear();
	}

	fTurnCommitted  = false;
	fCompactPending = false;
	fLearnPending   = false;
	fTooLong        = false;
	fRetryMessage   = nullptr;

	_Spawn();
}


// Resend the message a too-long rejection held back (CommitTurn,
// kTooLong), on top of the history the auto-compaction just replaced.
bool
ChatSession::StartRetry()
{
	if (fRetryMessage.is_null()) return false;

	fPendingAssistantText.clear();
	fPendingUserText.clear();
	const nlohmann::json& c = fRetryMessage["content"];
	if (c.is_string()) {
		fPendingUserText = c.get<std::string>();
	} else if (c.is_array()) {
		for (const auto& b : c)
			if (b.is_object() && b.value("type", "") == "text") {
				fPendingUserText = b.value("text", std::string{});
				break;
			}
	}

	fWorkerMessages = fMessages;
	fWorkerMessages.push_back(std::move(fRetryMessage));
	fRetryMessage   = nullptr;

	fTurnCommitted  = false;
	fCompactPending = false;
	fLearnPending   = false;
	fTooLong        = false;

	_Spawn();
	return true;
}


// /compact: ask Claude to persist file summaries via WriteAttr and then
// summarise the conversation. Same wording as the CLI (commands.cpp) so
// both front-ends behave identically.
void
ChatSession::StartCompact()
{
	fPendingUserText.clear();
	fPendingAssistantText.clear();

	// The summary request carries the whole history, so a conversation that
	// has outgrown the window could never be compacted (400 "prompt is too
	// long", history unchanged). Send a shrunk copy instead: no thinking,
	// capped tool payloads, oldest turns dropped if still too big. Budget:
	// half the window at a conservative 3 bytes per token, which leaves room
	// for the system prompt, the WriteAttr tool rounds and the reply.
	const int window = models::DetectContextWindow(fModel,
		config::Load().compact_context_window);
	const size_t budget = static_cast<size_t>(window > 0 ? window : 200000)
		/ 2 * 3;
	fWorkerMessages = config::ShrinkForSummary(fMessages, budget);
	config::LogLine("compact: history " + std::to_string(fMessages.size())
		+ " msgs -> " + std::to_string(fWorkerMessages.size())
		+ " msgs, budget " + std::to_string(budget) + " bytes");
	fWorkerMessages.push_back({
		{"role", "user"},
		{"content",
			"Two tasks, in order:\n"
			"\n"
			"1. For each source file you've gained real understanding of "
			"during this conversation, call WriteAttr to persist a concise "
			"one-line claude:summary capturing what the file is for. Only "
			"write for files you could confidently describe \xE2\x80\x94 skip "
			"files only mentioned in passing. WriteAttr is auto-approved and "
			"restricted to the claude:* namespace, so these writes are cheap "
			"and safe. This lets future sessions start with accurate "
			"summaries instead of mechanical placeholders.\n"
			"\n"
			"2. Then summarize the preceding conversation in 2-3 short "
			"paragraphs, preserving important context, decisions, code, and "
			"open questions. Reply with only the summary after the WriteAttr "
			"calls."},
	});

	fTurnCommitted  = false;
	fCompactPending = true;
	fLearnPending   = false;
	fTooLong        = false;   // keep fRetryMessage: resent after this

	_Spawn();
}


// /learn: distil a SKILL.md. `request` is the user's focus text; empty
// means "this conversation".
void
ChatSession::StartLearn(const std::string& request)
{
	fPendingUserText.clear();
	fPendingAssistantText.clear();

	fWorkerMessages = fMessages;
	fWorkerMessages.push_back({
		{"role", "user"},
		{"content", learn::BuildPrompt(request)},
	});

	fTurnCommitted  = false;
	fCompactPending = false;
	fLearnPending   = true;   // rescan skills when this turn finishes
	fTooLong        = false;

	_Spawn();
}


// Shared worker spawn: assumes fWorkerMessages is prepared. Streams the
// reply through a fresh GuiSink and posts MSG_TOKENS / MSG_WORKER_DONE to
// fTarget — the owning tab view, NOT the window. That is what lets a
// background tab keep streaming into its own transcript.
void
ChatSession::_Spawn()
{
	// Reserve the session for this worker under the live-list lock, the
	// same one Claim() takes. The tab checked IsBusy() before calling in,
	// but a colleague's Ask on another thread can claim the session in
	// between; two turns in one session would share (and free) one sink.
	// If that happened, refuse this turn cleanly: nothing was sent, so
	// nothing is recorded, and MSG_WORKER_DONE returns the tab to idle.
	{
		std::lock_guard<std::mutex> lock(g_liveMutex);
		if (!fDelegated.load())
			fWorkerRunning.store(true);
	}
	if (!fWorkerRunning.load()) {
		fPendingUserText.clear();
		fPendingAssistantText.clear();
		fWorkerMessages = nlohmann::json::array();
		fCompactPending = false;
		fLearnPending   = false;
		const BMessenger target = Target();
		gui::GuiSink notice(target);
		notice.OnError("A colleague is using this conversation right now, so "
		               "this was not sent. Try again when they finish.");
		target.SendMessage(gui::MSG_WORKER_DONE);
		return;
	}

	const config::Auth auth         = fAuth;
	const std::string  model        = fModel;
	const int          maxTokens    = fMaxTokens;
	// Compose under THIS session's plan mode: the prompt gains the
	// "propose a plan, don't act" directive only when this conversation
	// asked for it. Composed on the owning thread, hence the scope here as
	// well as in the worker below.
	const bool         planMode     = fPlanMode;
	// Resolved ONCE and used for both the system prompt and the tool
	// sandbox below, so the model can never be told a different directory
	// from the one its tools actually use.
	const std::string  effectiveDir = EffectiveWorkingDir();
	std::string        systemPrompt;
	{
		api::ScopedPlanMode planScope(planMode);
		// The skills index and the team block are both emitted during
		// composition (config::ComposeSystemTiers), and both scopes are
		// thread_local — so installing them only in the worker below
		// would be too late AND on the wrong thread. Without them here a
		// role-scoped skill is written and stored correctly but filters
		// nothing, and every role sees every other role's procedures.
		agents::ScopedRegistry agentScope(Agents());
		// This project's skills, not whichever window loaded last
		// (skills.h, "Which set").
		skills::ScopedSkills   skillSet(skills::ForProject(ProjectDir()));
		skills::ScopedRole     skillScope(Role());
		systemPrompt = config::ComposeSystem(_RoleSystemPrompt(), effectiveDir);
	}
	const BMessenger   target       = Target();
	// Captured by value so the worker's tool sandbox is this session's
	// working directory even if the user edits the setting mid-turn.
	const std::string  workingDir   = effectiveDir;
	// Resolved on the owning thread like the prompt above.
	const std::vector<std::string> allowedTools = _AllowedTools();

	fOwnedSink = new gui::GuiSink(target);
	fSink      = fOwnedSink;
	gui::GuiSink* sink = fOwnedSink;
	sink->BeginMessage("assistant");

	// When remote control is active, mirror this locally-typed turn to the
	// phone: stream to a TelegramSink for the primary chat in addition to
	// the GUI. Capture the prompt now (on the owning thread) so the worker
	// can send a "> prompt" preamble before the reply streams.
	telegram::RemoteControl* remote =
		(fRemote && fRemote->Running()) ? fRemote : nullptr;
	const std::string promptText = fPendingUserText;

	fWorkerRunning.store(true);
	// fWorkerMessages is mutated through `this`; the owning thread does not
	// touch it until after Join() in the MSG_WORKER_DONE handler, so there
	// is no data race.
	const std::function<std::string()> inheritCompose =
		_InheritedSystemComposer(effectiveDir);
	fWorker = std::thread([this, auth, model, maxTokens, systemPrompt, sink,
	                       remote, promptText, target, workingDir, planMode,
	                       allowedTools, inheritCompose]() {
		// Anchor tool execution to THIS session's working directory. The
		// context is thread-local, so two tabs running turns at once each
		// get their own sandbox root instead of sharing the process cwd
		// (docs/TABS_PLAN.md §4).
		tools::ScopedContext toolContext({workingDir, &fTodos, allowedTools});
		// So a colleague asked from within this turn knows who is asking.
		ScopedCurrent current(this);
		// Route every interruption check in api:: to THIS session's flag,
		// so Stop in one tab cannot cancel a turn in another — and so
		// starting a turn here cannot clear another tab's pending cancel.
		api::ScopedCancelFlag cancelScope(&fCancel);
		// This session's project roles, for everything downstream on this
		// thread: api.cpp resolving a subagent_type, config.cpp emitting
		// SystemBlock(). Without it they would fall back to the process
		// default and could see another project's team.
		agents::ScopedRegistry agentScope(Agents());
		// This project's skills, not whichever window loaded last
		// (skills.h, "Which set").
		skills::ScopedSkills   skillSet(skills::ForProject(ProjectDir()));
		// Scope the skills index to this person's role, so a Developer's
		// procedures do not clutter a Designer's prompt. Shared skills (no
		// role of their own) stay visible to everyone.
		skills::ScopedRole skillScope(Role());
		// Plan mode gates which tools are even advertised to the model, so
		// it must be this session's value on the worker too.
		api::ScopedPlanMode planScope(planMode);
		// Sub-agents build on the role-free base, not on systemPrompt.
		subagent::ScopedInheritedSystem inherit(inheritCompose);
		fCancel.store(false, std::memory_order_relaxed);

		// Nothing may escape this lambda: an exception leaving a
		// std::thread calls std::terminate() and kills the whole app.
		// api::SendWithTools() reaches nlohmann::json, which throws on a
		// truncated or malformed SSE chunk, so this is a live path.
		// (Ported from bb2918c, which fixed it in the window-owned worker
		// this one replaced.)
		//
		// The tab joins this thread, deletes fSink and stops the spinner
		// when MSG_WORKER_DONE arrives. If it were never posted the tab
		// would stay stuck "busy" with the turn unrecoverable, so it is
		// posted on every exit path.
		struct DoneGuard {
			BMessenger target;
			~DoneGuard() { target.SendMessage(gui::MSG_WORKER_DONE); }
		} doneGuard { BMessenger(target) };

		// Releases the remote turn lock however this scope exits. Armed
		// only once the turn is actually acquired, so acquire/release
		// stay balanced (the old code released whenever remote was
		// non-null even though it acquired only with a primary user).
		struct TurnGuard {
			telegram::RemoteControl* remote = nullptr;
			~TurnGuard() { if (remote) remote->ReleaseTurn(); }
		} turnGuard;
		// NOTE: GUI auto-compaction runs as its own turn after this one
		// (ChatTabView, MSG_AUTO_COMPACT), and the GUI takes no pre-turn
		// snapshot, so its history critical section really is just the
		// turn — unlike the CLI, which holds the token across the
		// snapshot and rollback too (session.cpp run_turn).

		// With no remote, the active sink is just the GuiSink. With remote
		// active, tee the GuiSink and a TelegramSink so the turn appears on
		// both surfaces. AcquireTurn() serialises against the remote poll
		// loop so a phone turn and a GUI turn never run concurrently.
		std::unique_ptr<telegram::TelegramSink> tgSink;
		std::unique_ptr<TeeSink>                tee;
		OutputSink* active = sink;

		try {
			if (remote && remote->PrimaryUserId() != 0) {
				remote->AcquireTurn();
				turnGuard.remote = remote;
				remote->SendPromptNotice(promptText);
				tgSink = std::make_unique<telegram::TelegramSink>(
					remote->GetClient(),
					remote->PrimaryUserId(),
					remote->AllowDestructive(),
					remote->AllowedToolsRef(),
					remote->PermQueueRef());
				tgSink->BeginMessage("assistant");
				tee = std::make_unique<TeeSink>(sink, tgSink.get());
				active = tee.get();
			}

			const api::SendResult result = api::SendWithTools(auth, model,
				maxTokens, fWorkerMessages, systemPrompt, active);
			sink->EndMessage();
			if (tgSink) tgSink->EndMessage();

			BMessage tokMsg(gui::MSG_TOKENS);
			tokMsg.AddInt32("input",  result.input_tokens);
			tokMsg.AddInt32("output", result.output_tokens);
			tokMsg.AddInt32("max",    maxTokens);
			tokMsg.AddBool("ok", result.exit_code == 0);
			tokMsg.AddInt32("context", result.context_tokens);
			tokMsg.AddBool("too_long", result.prompt_too_long);
			BMessenger(target).SendMessage(&tokMsg);
		} catch (const std::exception& e) {
			sink->OnError(std::string("turn failed: ") + e.what());
			sink->EndMessage();
			config::LogLine(std::string("worker exception: ") + e.what());
		} catch (...) {
			sink->OnError("turn failed: unknown exception");
			sink->EndMessage();
			config::LogLine("worker exception: unknown");
		}
		// doneGuard posts MSG_WORKER_DONE; turnGuard releases the remote.
	});
	// NOTE: do NOT detach — joined in Join() so fSink is never freed while
	// the worker still holds it.
}


void
ChatSession::Cancel()
{
	if (!fWorkerRunning.load()) return;
	fCancel.store(true, std::memory_order_relaxed);

	// If the worker is parked on an unanswered prompt it is in sem_wait,
	// not inside the API call, so it will never observe the flag above.
	// Stop used to do nothing at all in that state and read as dead. Deny
	// the prompt to release it; the cancel flag is then seen immediately.
	if (fSink != nullptr) fSink->ReleasePending();
	fAwaiting.store(Awaiting::kNone);
	fPendingPrompt.MakeEmpty();

	// The view's MSG_WORKER_DONE handler restores the idle state.
}


void
ChatSession::Join()
{
	fWorkerRunning.store(false);
	// Deny-then-join: joining a worker parked on an unanswered prompt
	// would block forever, hanging tab close and window quit.
	if (fSink != nullptr) fSink->ReleasePending();
	fAwaiting.store(Awaiting::kNone);
	fPendingPrompt.MakeEmpty();
	if (fWorker.joinable()) fWorker.join();
	// Free only the sink we own. fSink may point at a DelegateSink on
	// another thread's stack right now — a colleague is answering an Ask
	// in this session — and that pointer is not ours to free. Leaving it
	// in place is safe: the delegated turn restores it from fOwnedSink
	// when it finishes, and finds nullptr there if we got here first.
	if (fSink == fOwnedSink) fSink = nullptr;
	delete fOwnedSink;
	fOwnedSink = nullptr;
}


// Commit the turn to history. On a clean completion adopt the full array
// the worker built — it holds the user turn plus any tool_use /
// tool_result blocks and the assistant's final content, so tool context
// survives into the next turn. On cancellation fall back to the plain
// user/assistant text, so a half-finished tool exchange doesn't leave an
// orphaned tool_use that would 400 the API.
ChatSession::TurnOutcome
ChatSession::CommitTurn()
{
	TurnOutcome outcome = TurnOutcome::kNormal;
	{
		// Hold fMessagesMutex while swapping/appending so the remote-control
		// poller's history snapshot never observes a half-updated or
		// moved-from array.
		std::lock_guard<std::mutex> lock(fMessagesMutex);

		if (fCompactPending) {
			if (fTurnCommitted && !fPendingAssistantText.empty()) {
				fMessages = nlohmann::json::array({
					{{"role", "user"},
					 {"content", "[previous conversation context follows]"}},
					{{"role", "assistant"}, {"content", fPendingAssistantText}},
				});
				outcome = TurnOutcome::kCompacted;
			} else {
				outcome = TurnOutcome::kCompactFailed;
			}
			fCompactPending = false;
		} else if (fTooLong) {
			// Rejected before the model saw it: nothing happened, so the
			// history must not grow (appending would make every later
			// request longer still). Hold the user message — the first one
			// the turn added — so it can be resent after a compaction.
			if (fWorkerMessages.is_array()
					&& fWorkerMessages.size() > fMessages.size())
				fRetryMessage = fWorkerMessages[fMessages.size()];
			else if (!fPendingUserText.empty())
				fRetryMessage = {{"role", "user"},
				                 {"content", fPendingUserText}};
			fTooLong = false;
			outcome  = TurnOutcome::kTooLong;
		} else if (fTurnCommitted && fWorkerMessages.is_array()
				&& !fWorkerMessages.empty()) {
			fMessages = std::move(fWorkerMessages);
		} else {
			if (!fPendingUserText.empty())
				fMessages.push_back({{"role", "user"},
				                     {"content", fPendingUserText}});
			if (!fPendingAssistantText.empty())
				fMessages.push_back({{"role", "assistant"},
				                     {"content", fPendingAssistantText}});
		}
	}

	fWorkerMessages = nlohmann::json::array();
	fPendingUserText.clear();
	fPendingAssistantText.clear();
	++fTurnCount;

	return outcome;
}


void
ChatSession::SetTurnCommitted(bool committed)
{
	fTurnCommitted = committed;
}


// ─────────────────────────────────────────────────────────────────────────
// Persistence
// ─────────────────────────────────────────────────────────────────────────

void
ChatSession::Save()
{
	// An empty conversation is not worth a file — except a person, who
	// exists from the moment they are created: they must appear in the
	// tree and be restored on relaunch before their first turn.
	const std::string person = Person();
	if (fMessages.empty() && person.empty()) return;
	const std::string saved = session::Save(
		SessionPath(),
		// A person with nothing discussed yet is filed under their name,
		// which also seeds a readable filename slug.
		fConvTopic.empty() ? (person.empty() ? "Untitled" : person)
		                   : fConvTopic,
		fModel,
		fTurnCount,
		fMessages,
		Settings());
	if (!saved.empty())
		SetSessionPath(saved);
}


bool
ChatSession::Load(const std::string& path)
{
	nlohmann::json loaded = session::Load(path);
	if (!loaded.is_array()) return false;

	{
		std::lock_guard<std::mutex> lock(fMessagesMutex);
		fMessages = std::move(loaded);
	}

	// Loading replaces the conversation: the turn count is recomputed by
	// the caller as it replays the transcript, and the topic is re-derived
	// from the first user message. Leaving the old values would carry the
	// previous conversation's title and turn total into this one.
	fTurnCount = 0;
	fConvTopic.clear();
	ResetTokens();

	session::SessionSettings settings;
	if (session::LoadSettings(path, settings))
		ApplySettings(settings);

	SetSessionPath(path);
	return true;
}


// ─────────────────────────────────────────────────────────────────────────
// Identity — read cross-thread, so copied out under fIdentityMutex
// ─────────────────────────────────────────────────────────────────────────

std::string
ChatSession::Role() const
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	return fRole;
}


void
ChatSession::SetRole(const std::string& r)
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	fRole = r;
}


std::string
ChatSession::Person() const
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	return fPerson;
}


void
ChatSession::SetPerson(const std::string& p)
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	fPerson = p;
}


std::string
ChatSession::SessionPath() const
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	return fSessionPath;
}


void
ChatSession::SetSessionPath(const std::string& p)
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	fSessionPath = p;
}


void
ChatSession::SetAgents(agents::RegistryPtr r)
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	fAgents = std::move(r);
}


// ─────────────────────────────────────────────────────────────────────────
// Remote-control registry
// ─────────────────────────────────────────────────────────────────────────

// Register this session so the phone can list it via /sessions and route
// prompts to it via /session N. A prompt routed here runs against THIS
// session's conversation and its reply is mirrored into THIS session's
// transcript via MSG_REMOTE_APPEND. Idempotent.
void
ChatSession::Register()
{
	if (fRegistrySessionId != 0) return;

	auto provider = [this]() -> nlohmann::json {
		std::lock_guard<std::mutex> lock(fMessagesMutex);
		return fMessages;
	};

	auto appender = [this](nlohmann::json userMsg, nlohmann::json asstMsg) {
		BMessage msg(gui::MSG_REMOTE_APPEND);
		msg.AddString("user", userMsg.dump().c_str());
		msg.AddString("assistant", asstMsg.dump().c_str());
		// Target() is read at send time, not captured: the tab sets it when
		// it adopts this session, and re-points it if the tab is moved to
		// another window. A captured copy would either be empty (if Register
		// ran first) or still address the old window after a move.
		Target().SendMessage(&msg);
	};

	// No live sink factory: the appender renders the finished turn into the
	// owning tab via the proven MSG_REMOTE_APPEND path. Live token-by-token
	// cross-window streaming is a later refinement.
	fRegistrySessionId = telegram::SessionRegistry::Instance().Register(
		nullptr, Label(), fModel,
		std::move(provider), std::move(appender), nullptr);

	config::LogLine("gui session registered id="
		+ std::to_string(fRegistrySessionId));
}


void
ChatSession::Unregister()
{
	if (fRegistrySessionId == 0) return;
	telegram::SessionRegistry::Instance().Unregister(fRegistrySessionId);
	config::LogLine("gui session unregistered id="
		+ std::to_string(fRegistrySessionId));
	fRegistrySessionId = 0;
}


// ─────────────────────────────────────────────────────────────────────────
// Role-derived prompt and allow-list
// ─────────────────────────────────────────────────────────────────────────

std::string
ChatSession::_RoleSystemPrompt() const
{
	// Identity first: a person must know their own name, because the
	// transcript labels them by it and colleagues address them by it
	// through Ask. Then the role's prompt as the persona, then the
	// session's own system prompt as the user's extra instructions on
	// top — the same shape as a subagent in api.cpp. A role that no
	// longer resolves (definition deleted) degrades to the plain prompt
	// rather than failing the turn.
	std::string out;
	const std::string person = Person();
	const std::string role   = Role();
	const agents::RegistryPtr registry = Agents();
	if (!person.empty()) {
		out = "Your name is " + person + ".";
		std::string job = role;
		if (const agents::Agent* a = role.empty() ? nullptr : registry->Find(role))
			if (!a->title.empty()) job = a->title;
		if (!job.empty())
			out += " You are the " + job + " on this project's team.";
		out += " Colleagues and the user address you by name; answer as "
		       "yourself, not as an assistant.";
	}
	if (!role.empty()) {
		if (const agents::Agent* agent = registry->Find(role))
			if (!agent->prompt.empty())
				out += (out.empty() ? "" : "\n\n") + agent->prompt;
	}
	if (!fSystemPrompt.empty())
		out += (out.empty() ? "" : "\n\n") + fSystemPrompt;
	return out;
}


// What a sub-agent started from this session's turn (Task, StartTask)
// builds on: project memory and the user's own instructions, composed
// WITHOUT this session's identity and role persona — those belong to this
// person, not to whoever they delegate to (subagent.h, "What a sub-agent
// inherits"). Composed under an empty role so the skills index shows only
// shared skills, not this person's role-scoped ones. Copies are taken now,
// on the calling thread; the returned generator runs later on the turn's
// thread, where the project's registry and skills are installed.
std::function<std::string()>
ChatSession::_InheritedSystemComposer(const std::string& workingDir) const
{
	return [userPrompt = fSystemPrompt, workingDir]() {
		skills::ScopedRole noRole{std::string()};
		return config::ComposeSystem(userPrompt, workingDir);
	};
}


// The project's roles. Set by the owning window; otherwise resolved from
// this session's own project directory, so a session that never had one
// handed to it still sees the right team rather than an empty registry.
agents::RegistryPtr
ChatSession::Agents() const
{
	std::lock_guard<std::mutex> lock(fIdentityMutex);
	if (!fAgents)
		fAgents = agents::ForProject(paths::ProjectAgentsDir(fProjectDir));
	return fAgents;
}


std::vector<std::string>
ChatSession::_AllowedTools() const
{
	const std::string role = Role();
	if (role.empty()) return {};
	const agents::RegistryPtr registry = Agents();   // keeps `agent` alive
	const agents::Agent* agent = registry->Find(role);
	return agent != nullptr ? agents::ToolAllowList(*agent)
	                        : std::vector<std::string>{};
}


// ─────────────────────────────────────────────────────────────────────────
// Team: delegated turns and the Ask tool
// ─────────────────────────────────────────────────────────────────────────

bool
ChatSession::Claim()
{
	std::lock_guard<std::mutex> lock(g_liveMutex);
	if (fRetired || fWorkerRunning.load()) return false;
	bool expected = false;
	return fDelegated.compare_exchange_strong(expected, true);
}


// Find and claim in ONE critical section. Returning an unclaimed pointer
// and claiming it afterwards is the bug this replaces: between the two,
// the owning window could close the tab and free the session.
ChatSession*
ChatSession::ClaimLive(const std::string& sessionPath, bool* busy)
{
	if (busy != nullptr) *busy = false;
	if (sessionPath.empty()) return nullptr;
	std::lock_guard<std::mutex> lock(g_liveMutex);
	for (ChatSession* s : g_live) {
		if (s->fRetired || s->SessionPath() != sessionPath) continue;
		bool expected = false;
		if (!s->fWorkerRunning.load()
		    && s->fDelegated.compare_exchange_strong(expected, true))
			return s;
		if (busy != nullptr) *busy = true;
		return nullptr;
	}
	return nullptr;
}


bool
ChatSession::Retire()
{
	std::lock_guard<std::mutex> lock(g_liveMutex);
	if (fDelegated.load()) return false;
	fRetired = true;
	g_live.erase(std::remove(g_live.begin(), g_live.end(), this), g_live.end());
	return true;
}


bool
ChatSession::RetireAll(const std::vector<ChatSession*>& sessions)
{
	std::lock_guard<std::mutex> lock(g_liveMutex);
	for (const ChatSession* s : sessions)
		if (s != nullptr && s->fDelegated.load()) return false;
	for (ChatSession* s : sessions) {
		if (s == nullptr) continue;
		s->fRetired = true;
		g_live.erase(std::remove(g_live.begin(), g_live.end(), s), g_live.end());
	}
	return true;
}


bool
ChatSession::AnyBusy()
{
	std::lock_guard<std::mutex> lock(g_liveMutex);
	for (const ChatSession* s : g_live)
		if (s->fWorkerRunning.load() || s->fDelegated.load()) return true;
	return false;
}


ChatSession*
ChatSession::CurrentOnThread()
{
	return tl_current;
}


bool
ChatSession::RunDelegatedTurn(const std::string& from,
                              const std::string& request,
                              std::string* reply, std::string* error,
                              const std::string& progressPath,
                              BMessenger progressTarget)
{
	// The claim is the caller's (see the header). Running unclaimed would
	// let the owning window free this session mid-turn, so refuse loudly
	// rather than proceed on a pointer nothing protects.
	if (!fDelegated.load()) {
		if (error) *error = "internal error: delegated turn was not claimed";
		config::LogLine("RunDelegatedTurn called without a claim");
		return false;
	}

	// Copied before the claim is released: after Release the window may
	// destroy this session at once, so the idle notice below must not
	// read anything through `this`.
	const BMessenger target = Target();
	const bool ok = _DelegatedTurn(from, request, reply, error, progressPath,
	                               progressTarget);

	// Stop the spinner on every exit path — success, failure and
	// exception alike. Sent while still claimed so the tab cannot have
	// been torn down; the message itself does not depend on `this`.
	BMessage idle(gui::MSG_DELEGATE_BUSY);
	idle.AddBool("busy", false);
	target.SendMessage(&idle);

	// Release is the last touch of `this`.
	fDelegated.store(false);
	return ok;
}


bool
ChatSession::_DelegatedTurn(const std::string& from,
                            const std::string& request,
                            std::string* reply, std::string* error,
                            const std::string& progressPath,
                            BMessenger progressTarget)
{
	auto fail = [&](const std::string& why) {
		if (error) *error = why;
		return false;
	};

	// Everything a normal turn resolves on the owning thread is resolved
	// here on the asker's thread instead; the session's fields are not
	// being mutated meanwhile because the session is not busy.
	const config::Auth        auth        = fAuth;
	const std::string         model       = fModel;
	const int                 maxTokens   = fMaxTokens;
	const std::string         effectiveDir = EffectiveWorkingDir();
	// Composed under THIS colleague's role, not the asker's. The scopes
	// are thread_local and we are running on the asker's thread, which
	// still has THEIR registry and role installed from _Spawn() — so
	// without shadowing them here the colleague would be handed the
	// asker's skill index and answer from somebody else's procedures.
	//
	// Plan mode is deliberately NOT shadowed: the asker's flag stays in
	// force, so a user in plan mode cannot have a colleague act for them.
	std::string               systemPrompt;
	{
		agents::ScopedRegistry agentScope(Agents());
		// This project's skills, not whichever window loaded last
		// (skills.h, "Which set").
		skills::ScopedSkills   skillSet(skills::ForProject(ProjectDir()));
		skills::ScopedRole     skillScope(Role());
		systemPrompt = config::ComposeSystem(_RoleSystemPrompt(), effectiveDir);
	}
	const std::vector<std::string> allowedTools = _AllowedTools();

	// The request, framed so the colleague knows it is not the user
	// talking and who it is from. Their reply is written as if answering
	// that colleague.
	const std::string content =
		"(Request from " + from + ", a colleague on this project. Answer "
		"them directly; they do not see this conversation.)\n\n" + request;
	nlohmann::json messages;
	{
		std::lock_guard<std::mutex> lock(fMessagesMutex);
		messages = fMessages;
	}
	const nlohmann::json userMsg = {{"role", "user"}, {"content", content}};
	messages.push_back(userMsg);

	// Permission prompts and tool status go to THIS session's tab; the
	// text does not stream (see DelegateSink). fSink is what the tab uses
	// to deliver the permission reply, so it must point at this sink for
	// the duration.
	DelegateSink sink(Target(), progressPath, progressTarget);
	fSink = &sink;
	sink.OnNotice("\xF0\x9F\xA4\x9D " + from + " asks\xE2\x80\xA6");   // 🤝

	// Start the tab's spinner. Nothing else will: every streaming callback
	// is muted above, so without this the tab shows one notice line and
	// then sits apparently idle until the whole turn lands.
	{
		BMessage busy(gui::MSG_DELEGATE_BUSY);
		busy.AddBool("busy", true);
		Target().SendMessage(&busy);
	}

	api::SendResult result;
	bool threw = false;
	{
		tools::ScopedContext toolContext({effectiveDir, &fTodos, allowedTools});
		ScopedCurrent current(this);
		// Same shadowing as the prompt above, for the duration of the
		// turn: any tool the colleague runs (a nested Ask resolving a
		// role, a Skill invocation) must resolve against THEIR team and
		// THEIR skills, not the asker's.
		agents::ScopedRegistry agentScope(Agents());
		// This project's skills, not whichever window loaded last
		// (skills.h, "Which set").
		skills::ScopedSkills   skillSet(skills::ForProject(ProjectDir()));
		skills::ScopedRole     skillScope(Role());
		// A sub-agent started in THIS colleague's turn inherits their
		// role-free base — not theirs with persona, and not the asker's.
		subagent::ScopedInheritedSystem inherit(
			_InheritedSystemComposer(effectiveDir));
		// The asker's cancel flag stays installed on this thread: Stop in
		// the asker's tab stops the colleague's turn too, which is what a
		// user pressing Stop means.
		try {
			result = api::SendWithTools(auth, model, maxTokens, messages,
			                            systemPrompt, &sink);
		} catch (const std::exception& e) {
			// Same exposure as the worker: a throw here would unwind the
			// ASKER's worker thread and terminate the app.
			config::LogLine(std::string("delegated turn exception: ") + e.what());
			threw = true;
		} catch (...) {
			config::LogLine("delegated turn exception: unknown");
			threw = true;
		}
	}

	// Hand the session back its own sink rather than a value captured on
	// entry. If the tab was closed while this turn ran, Join() has already
	// deleted the sink that was active then; writing that stale pointer
	// back would resurrect it for the next Join() to free a second time.
	// fOwnedSink is authoritative — it is nullptr exactly when Join() ran.
	// The guard keeps us from clobbering a newer sink if one appeared.
	if (fSink == &sink)
		fSink = fOwnedSink;

	if (threw || result.exit_code != 0 || result.assistant_text.empty())
		return fail(Label() + " could not answer (request failed).");

	AddTokens(result.input_tokens, result.output_tokens);

	// Append and render through the tab, exactly as a Telegram-routed turn
	// is: the tab owns the transcript view and the save.
	const nlohmann::json asstMsg = {{"role", "assistant"},
	                                {"content", result.assistant_text}};
	BMessage msg(gui::MSG_REMOTE_APPEND);
	msg.AddString("user",      userMsg.dump().c_str());
	msg.AddString("assistant", asstMsg.dump().c_str());
	msg.AddString("from",      from.c_str());
	Target().SendMessage(&msg);

	if (reply) *reply = result.assistant_text;
	return true;
}


void
ChatSession::AddNote(const std::string& note)
{
	fNotes.push_back(note);
}


void
ChatSession::InstallTeamHooks()
{
	// The team is <project>/.claude/team and nothing else (team.h): no
	// global session store, no live tabs from other projects, no fallback.
	// Each member's conversation is the session file the team file names;
	// a colleague who is not live is opened on demand (MSG_OPEN_PERSON to
	// the asker's window) and waited for.
	auto onDisk = [](const std::string& projectDir) {
		return team::Load(projectDir);
	};
	auto lower = [](std::string s) {
		for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return s;
	};
	auto jobOf = [](const std::string& role) {
		if (const agents::Agent* a = role.empty() ? nullptr : agents::Find(role))
			if (!a->title.empty()) return a->title;
		return role;
	};

	// Find a colleague for `who` (a name, or a role for whoever in it is
	// free), opening their conversation if it is not open, and CLAIM it —
	// shared by Ask and by StartTask's hand-over, so the two resolve people
	// identically. On success the caller owns the claim and must run
	// RunDelegatedTurn (which releases it) or ReleaseClaim().
	struct Claimed {
		ChatSession*      target = nullptr;
		std::string       name;
		tools::ToolResult error;
	};
	auto claimColleague = [=](const std::string& who) -> Claimed {
		auto fail = [](tools::ToolResult r) { Claimed c; c.error = std::move(r); return c; };
		ChatSession* asker = tl_current;
		if (asker == nullptr)
			return fail({"error: Ask needs a conversation to ask from", true});
		if (tl_chain.size() >= kMaxAskDepth)
			return fail({"error: delegation is already " + std::to_string(kMaxAskDepth)
			        + " deep; do this yourself.", true});

		const std::vector<team::Member> members = onDisk(asker->ProjectDir());
		const std::vector<size_t> candidates = team::Match(members, who, jobOf);
		if (candidates.empty()) {
			std::string names;
			for (const team::Member& m : members)
				names += (names.empty() ? "" : ", ") + m.name
				      + (m.role.empty() ? "" : " (" + jobOf(m.role) + ")");
			return fail({"error: no team member matches \"" + who + "\". "
			        "Team: " + (names.empty() ? "(none)" : names)
			        + ". If the role you need has nobody in it, say so "
			        "and stop — do not improvise.", true});
		}

		const std::string myPath = asker->SessionPath();
		ChatSession* target = nullptr;
		const team::Member* chosen = nullptr;
		bool askedSelf = false;
		std::string busyName, missing;

		// Cycle guard by name, before anything is claimed.
		auto onChain = [&](const std::string& name) {
			for (const std::string& n : tl_chain)
				if (lower(n) == lower(name)) return true;
			return false;
		};

		// First choice: someone already open and free.
		for (size_t i : candidates) {
			const team::Member& m = members[i];
			const std::string path = team::SessionPath(m);
			if (path.empty()) continue;
			if (path == myPath) { askedSelf = true; continue; }
			if (onChain(m.name)) { busyName = m.name; continue; }
			bool busy = false;
			if (ChatSession* s = ClaimLive(path, &busy)) {
				target = s; chosen = &m; break;
			}
			if (busy && busyName.empty()) busyName = m.name;
		}

		// Otherwise open the first one who is not open yet, and wait
		// for their tab to come live. The window's looper is free (we
		// are on a worker thread), so this is a short wait.
		for (size_t i = 0; target == nullptr && i < candidates.size(); ++i) {
			const team::Member& m = members[candidates[i]];
			const std::string path = team::SessionPath(m);
			if (path == myPath || onChain(m.name)) continue;
			if (path.empty() || access(path.c_str(), F_OK) != 0) {
				if (missing.empty())
					missing = m.name + " is on the team but has no "
					    "conversation file (" + (path.empty()
					    ? std::string("none named in .claude/team")
					    : path) + ")";
				continue;
			}
			bool busy = false;
			ClaimLive(path, &busy);   // never claims here: pass 1 failed
			if (busy) continue;       // open but busy: already reported

			BMessage open(gui::MSG_OPEN_PERSON);
			open.AddString("path", path.c_str());
			asker->Target().SendMessage(&open);
			for (int tick = 0; tick < 80; ++tick) {   // ≤ 8 s
				snooze(100000);
				busy = false;
				if (ChatSession* s = ClaimLive(path, &busy)) {
					target = s; chosen = &m; break;
				}
				if (busy) { if (busyName.empty()) busyName = m.name; break; }
			}
			if (target == nullptr && !busy && missing.empty())
				missing = m.name + "'s conversation could not be opened ("
				        + path + ")";
		}

		if (target == nullptr) {
			if (!busyName.empty())
				return fail({"error: " + busyName + " is in the middle of "
				        "something (or already waiting on this chain of "
				        "requests); try again shortly, or do it yourself.",
				        true});
			if (askedSelf)
				return fail({"error: that is you. Ask someone else, or just do it.",
				        true});
			return fail({"error: " + missing + ". Tell the user; do not "
			        "improvise.", true});
		}

	Claimed c;
	c.target = target;
	c.name   = chosen->name;
	return c;
	};

	// Every team hook funnels through the roster, and a tool whose
	// definition needs a non-empty roster is simply not offered (see
	// ask_definition / assign_definition in tools.cpp). So gating the
	// roster on the mode withdraws Ask, Assign and StartTask-with-a-person
	// in one place rather than four.
	tools::SetTeamHooks(
		[=]() {
			std::vector<tools::TeamMember> roster;
			const ChatSession* asker = tl_current;
			// Simple mode has no team, so it reports none and the
			// team tools disappear with it.
			if (asker == nullptr || !asker->TeamMode()) return roster;
			const std::string projectDir = asker->ProjectDir();
			for (const team::Member& m : onDisk(projectDir))
				roster.push_back({ m.name, jobOf(m.role) });
			return roster;
		},
		[=](const std::string& who, const std::string& request) -> tools::ToolResult {
			// Ask. Resolution goes through the team file and ends at a
			// session FILE, never at a live pointer found by name: live
			// names can be stale (the file is authoritative) and can
			// belong to another project's window. The live session is then
			// found and claimed by that path in one step (ClaimLive), so
			// no window can free it between being found and being used.
			ChatSession* asker = tl_current;
			const Claimed c = claimColleague(who);
			if (c.target == nullptr) return c.error;
			ChatSession* target = c.target;
			const std::string chosenName = c.name;

			const std::string from = !asker->Person().empty()
				? asker->Person() : asker->Label();

			tl_chain.push_back(chosenName);
			std::string reply, error;
			const bool ok = target->RunDelegatedTurn(from, request, &reply, &error);
			tl_chain.pop_back();

			if (!ok) return {"error: " + error, true};
			return {chosenName + " replies:\n\n" + reply, false};
		},
		[=](const std::string& who, const std::string& request) -> tools::ToolResult {
			// Assign: resolve the person the same way Ask does, but only to
			// a NAME — nobody is opened and nothing runs. The task goes on
			// the asker's project board; the window is told to refresh.
			ChatSession* asker = tl_current;
			if (asker == nullptr)
				return {"error: Assign needs a conversation to assign from", true};
			const std::vector<team::Member> members = onDisk(asker->ProjectDir());
			const std::vector<size_t> hits = team::Match(members, who, jobOf);
			const std::string person = hits.empty() ? std::string()
			                                        : members[hits.front()].name;
			if (person.empty()) {
				std::string names;
				for (const tools::TeamMember& m : tools::TeamRoster())
					names += (names.empty() ? "" : ", ") + m.name;
				return {"error: no team member matches \"" + who + "\". Team: "
				        + (names.empty() ? "(none)" : names), true};
			}
			if (asker->ProjectDir().empty())
				return {"error: this window has no project directory, so there "
				        "is no board to post to", true};
			const std::string from = asker->Person().empty() ? asker->Label()
			                                                 : asker->Person();
			const std::string path = board::Post(asker->ProjectDir(), request,
			                                     person, from);
			if (path.empty())
				return {"error: could not write the task to the board", true};
			asker->Target().SendMessage(gui::MSG_BOARD_CHANGED);
			return {"Posted to the board for " + person + ". It runs when the "
			        "user chooses; you will hear the result the next time you "
			        "speak. Do not wait for it — carry on.", false};
		});

	// StartTask with `person`: Ask without the wait. The colleague is found
	// and claimed on THIS (the asker's) thread, exactly as Ask does it; then
	// their turn runs on a detached thread and its reply lands in the
	// sub-task registry for TaskStatus. The claim keeps their session alive
	// (Retire refuses) until RunDelegatedTurn releases it at the very end,
	// so the thread never outlives what it points at. Nothing of the asker
	// is touched from that thread — only copies.
	tools::SetHandoverHook(
		[=](const std::string& who, const std::string& label,
		    const std::string& request) -> tools::ToolResult {
			ChatSession* asker = tl_current;
			if (asker == nullptr)
				return {"error: StartTask needs a conversation to hand work "
				        "over from", true};
			const Claimed c = claimColleague(who);
			if (c.target == nullptr) return c.error;
			ChatSession* const target = c.target;

			const std::string from = !asker->Person().empty()
				? asker->Person() : asker->Label();

			std::string refusal;
			// The card goes on the ASKER's project board, and the project is
			// read HERE — on the asker's thread, from the asker's session.
			// The sub-task registry is process-wide and the GUI has several
			// project windows open, so anything derived from the front window
			// would file a WebPositive2 task under whatever had focus.
			const std::string id = subagent::BeginOnBoard(
				c.name + ": " + (label.empty() ? std::string("task") : label),
				asker->ProjectDir(), request, c.name, from, &refusal);
			if (id.empty()) {
				target->ReleaseClaim();
				return {"error: " + refusal, true};
			}
			// So an open board view shows the card now rather than whenever
			// the node monitor next fires.
			asker->Target().SendMessage(gui::MSG_BOARD_CHANGED);
			const BMessenger askerTarget = asker->Target();
			// The request chain travels with the work, so a colleague who
			// Asks onward still counts toward the depth limit and cannot
			// loop back to anyone upstream.
			std::vector<std::string> chain = tl_chain;
			chain.push_back(c.name);
			// Plan mode is the asker's, as with Ask: a user in plan mode
			// cannot have a colleague act for them, even in the background.
			const bool plan = api::PlanModeActive();
			const std::string name = c.name;

			std::thread([target, from, request, id, chain, plan, name,
			             askerTarget]() {
				tl_chain = chain;
				api::ScopedPlanMode planScope(plan);
				// THEIR Stop: the tab the work shows up in is the one a user
				// would press it in. Not the asker's — this is detached from
				// the asker's turn by design.
				target->CancelFlag().store(false);
				api::ScopedCancelFlag cancelScope(&target->CancelFlag());
				std::string reply, error;
				bool ok = false;
				try {
					ok = target->RunDelegatedTurn(from, request, &reply, &error);
				} catch (...) {
					error = "the turn failed with an exception";
				}
				subagent::Complete(id, ok, ok
					? name + " replies:\n\n" + reply
					: "error: " + name + ": " + error);
				// Complete() has closed the card; tell the board view so it
				// moves out of In progress without waiting on the monitor.
				askerTarget.SendMessage(gui::MSG_BOARD_CHANGED);
			}).detach();

			return {"Handed to " + name + " as " + id + ". They work on it in "
			        "their own conversation (their tab shows it), with their own "
			        "role and tools, while you carry on. It is on the board as "
			        "\"In progress\" and closes itself when they finish. Collect "
			        "the reply with TaskStatus(id=\"" + id + "\") \xE2\x80\x94 do "
			        "not poll in a tight loop.", false};
		});

	// The Report tool. Not part of the team hooks — a report is addressed
	// to nobody — but installed here for the same reason: it needs the
	// project directory and the writer's name, and only a live session
	// knows either.
	tools::SetReportHook(
		[=](const std::string& title, const std::string& markdown)
			-> tools::ToolResult {
			ChatSession* author = tl_current;
			if (author == nullptr)
				return {"error: Report needs a conversation to report from", true};
			if (!author->TeamMode())
				return {"error: this window is in Simple mode, which has no "
				        "Reports view, so a filed report could not be read. "
				        "Answer in the conversation instead.", true};
			if (author->ProjectDir().empty())
				return {"error: this window has no project directory, so there "
				        "is nowhere to file a report", true};

			const std::string who = author->Person().empty() ? author->Label()
			                                                 : author->Person();
			const std::string path = reports::Write(author->ProjectDir(),
			                                        markdown, who, title);
			if (path.empty())
				return {"error: could not write the report", true};

			author->Target().SendMessage(gui::MSG_REPORTS_CHANGED);
			return {"Filed. It is in Views \xE2\x96\xB8 Reports as \""
			        + (title.empty() ? std::string("(untitled)") : title)
			        + "\".", false};
		});

	// The Schedule tools. Like Report, these need the project directory
	// and the caller's name, so they can only be installed by a live
	// session. ScheduleList is the read-only half and is offered in Plan
	// Mode; Schedule is not (tools.cpp IsReadOnly).
	tools::SetScheduleHooks(
		[=]() -> tools::ToolResult {
			ChatSession* caller = tl_current;
			if (caller == nullptr || caller->ProjectDir().empty())
				return {"error: this window has no project directory, so it "
				        "has no schedule", true};
			if (!caller->TeamMode())
				return {"error: this window is in Simple mode, which has no "
				        "schedule", true};

			const std::vector<schedule::Job> jobs =
				schedule::List(caller->ProjectDir());
			if (jobs.empty())
				return {"This project has no scheduled jobs.", false};

			const time_t now = std::time(nullptr);
			std::string out = std::to_string(jobs.size())
			                + (jobs.size() == 1 ? " scheduled job:\n"
			                                    : " scheduled jobs:\n");
			for (const schedule::Job& j : jobs) {
				out += "\n- \"" + j.title + "\" — "
				     + (j.assignee.empty() ? "anyone" : j.assignee)
				     + ", " + schedule::FormatCadence(j);
				if (const std::string q = schedule::FormatQuiet(j); !q.empty())
					out += ", quiet " + q;
				if (!j.enabled) {
					out += ", DISABLED";
				} else if (const time_t due = schedule::NextDue(j); due > 0) {
					const long mins = static_cast<long>(due - now) / 60;
					out += mins <= 0 ? ", due now"
					                 : ", next in " + std::to_string(mins) + "m";
				}
				if (j.lastRun == 0) {
					out += ", never run";
				} else {
					const long ago = static_cast<long>(now - j.lastRun) / 60;
					out += ", last run " + std::to_string(ago) + "m ago";
					if (!j.lastStatus.empty()) out += " (" + j.lastStatus + ")";
					else                       out += " (still running)";
				}
			}
			return {out, false};
		},
		[=](const tools::json& input) -> tools::ToolResult {
			ChatSession* caller = tl_current;
			if (caller == nullptr || caller->ProjectDir().empty())
				return {"error: this window has no project directory, so there "
				        "is no schedule to manage", true};
			if (!caller->TeamMode())
				return {"error: this window is in Simple mode, which has no "
				        "schedule. Nothing here runs on a timer.", true};

			const std::string root   = caller->ProjectDir();
			const std::string action = input.value("action", std::string{});
			const std::string title  = input.value("title",  std::string{});
			const std::string who    = caller->Person().empty()
			                         ? caller->Label() : caller->Person();

			// Find an existing job by title, case-insensitively. Titles are
			// what the model is given in ScheduleList, so they are the only
			// handle it has; paths are an implementation detail it never
			// sees.
			auto findByTitle = [&root](const std::string& want,
			                           schedule::Job& out) -> bool {
				auto lower = [](std::string s) {
					for (char& c : s)
						c = static_cast<char>(
							std::tolower(static_cast<unsigned char>(c)));
					return s;
				};
				for (const schedule::Job& j : schedule::List(root)) {
					if (lower(j.title) == lower(want)) { out = j; return true; }
				}
				return false;
			};

			const auto changed = [&caller]() {
				caller->Target().SendMessage(gui::MSG_SCHEDULE_CHANGED);
			};

			// Does this assignee resolve to anybody? team::Match takes a
			// name, a role, or a role's title and returns every holder, so an
			// empty result means nothing on this team would ever pick the job
			// up. Worth refusing at creation: a job with an unresolvable
			// assignee is not an error anywhere later â it posts no card,
			// makes no API call and leaves its clock alone, so it silently
			// retries every minute and shows only as "never run".
			auto resolves = [=](const std::string& who) {
				return !team::Match(onDisk(root), who, jobOf).empty();
			};
			auto whoIsAvailable = [=]() {
				std::vector<std::string> roles, names;
				for (const team::Member& m : onDisk(root)) {
					if (!m.role.empty()) {
						const std::string t = jobOf(m.role);
						if (std::find(roles.begin(), roles.end(), t) == roles.end())
							roles.push_back(t);
					}
					if (!m.name.empty()) names.push_back(m.name);
				}
				std::string out;
				for (const std::string& r : roles)
					out += (out.empty() ? "Roles: " : ", ") + r;
				for (size_t i = 0; i < names.size(); ++i)
					out += (i == 0 ? (out.empty() ? "People: " : ". People: ") : ", ")
					     + names[i];
				return out.empty() ? std::string("(this project has no team)") : out;
			};

			// Quiet hours, as given. Returns false only when something
			// was supplied that is not a time — an absent pair is not an
			// error, and the words meaning "none" clear the window.
			int quietFrom = -1, quietTo = -1;
			bool clearQuiet = false;
			{
				const std::string qf = input.value("quiet_from", std::string{});
				const std::string qt = input.value("quiet_to",   std::string{});
				auto meansNone = [](const std::string& s) {
					return s == "none" || s == "off" || s == "never";
				};
				if (meansNone(qf) || meansNone(qt)) {
					clearQuiet = true;
				} else if (!qf.empty() || !qt.empty()) {
					if (!schedule::ParseTimeOfDay(qf, quietFrom)
					    || !schedule::ParseTimeOfDay(qt, quietTo)) {
						return {"error: a quiet window needs both "
						        "`quiet_from` and `quiet_to` as times of day, "
						        "like \"02:00\" and \"09:00\".", true};
					}
					if (quietFrom == quietTo) {
						return {"error: a quiet window from and to the same "
						        "time would silence the job completely. Use "
						        "`disable` if that is what you want.", true};
					}
				}
			}

			// The time of day, as given. Absent is not an error; the words
			// meaning "none" clear it. Validated against the interval at
			// the point of use, because `update` may be changing both.
			int atMin = -1;
			bool clearAt = false;
			{
				const std::string a = input.value("at", std::string{});
				if (a == "none" || a == "off" || a == "never") {
					clearAt = true;
				} else if (!a.empty()
				           && !schedule::ParseTimeOfDay(a, atMin)) {
					return {"error: `at` must be a time of day like "
					        "\"09:00\", or \"none\" to remove it.", true};
				}
			}

			if (action == "create") {
				const std::string prompt = input.value("prompt", std::string{});
				const std::string person = input.value("person", std::string{});
				const std::string every  = input.value("every",  std::string{});
				if (prompt.empty() || person.empty() || every.empty())
					return {"error: creating a job needs `title`, `prompt`, "
					        "`person` and `every`", true};
				const int mins = agents::ParseSchedule(every);
				if (mins <= 0)
					return {"error: \"" + every + "\" is not an interval I "
					        "understand. Use \"30m\", \"2h\", \"daily\", "
					        "\"2d\" or \"weekly\" — at least a minute, at "
					        "most a week.",
					        true};
				if (!schedule::AtIsUsableWith(atMin, mins))
					return {"error: `at` needs an interval of whole days "
					        "(\"daily\", \"2d\", \"weekly\"). \"" + every
					        + "\" runs several times a day, so one time of "
					          "day cannot say when.", true};
				if (!resolves(person))
					return {"error: nothing on this team matches \"" + person
					        + "\", so the job could never run. Prefer a ROLE over a "
					          "person for recurring work: a role runs as whoever in "
					          "it is free, and survives someone being busy, renamed "
					          "or retired. " + whoIsAvailable(), true};
				// A duplicate title would make every later action ambiguous,
				// since title is the handle.
				schedule::Job clash;
				if (findByTitle(title, clash))
					return {"error: there is already a job called \"" + title
					        + "\". Update it, or pick another title.", true};

				const std::string path = schedule::Create(root, title, prompt,
				                                          person, who, mins,
				                                          quietFrom, quietTo,
				                                          atMin);
				if (path.empty())
					return {"error: could not create the job", true};
				changed();
				schedule::Job made;
				const bool readBack = schedule::Read(path, made);
				std::string note = "Scheduled \"" + title + "\" for " + person
				                 + ", "
				                 + (readBack ? schedule::FormatCadence(made)
				                             : schedule::FormatEvery(mins))
				                 + ".";
				if (quietFrom >= 0) {
					note += " Not between "
					      + schedule::FormatTimeOfDay(quietFrom) + " and "
					      + schedule::FormatTimeOfDay(quietTo)
					      + " — a run falling in there waits until the end "
					        "of the window.";
				}
				// Taken from NextDue rather than the interval: with a time
				// of day the first run is the next occurrence of that hour,
				// which is not one interval away and must not be reported
				// as if it were.
				const time_t due = readBack ? schedule::NextDue(made) : 0;
				const long wait = due > 0
					? static_cast<long>(due - std::time(nullptr)) / 60 : mins;
				note += " First run in "
				      + (wait >= 120 ? std::to_string(wait / 60) + " hours"
				                     : std::to_string(wait) + " minutes")
				      + ". It is in Views \xE2\x96\xB8 Scheduled Jobs.";
				return {note, false};
			}

			if (title.empty())
				return {"error: `" + action + "` needs `title` to say which "
				        "job to act on", true};
			schedule::Job job;
			if (!findByTitle(title, job))
				return {"error: there is no scheduled job called \"" + title
				        + "\". Call ScheduleList to see what there is.", true};

			if (action == "delete") {
				if (!schedule::Delete(job.path))
					return {"error: could not delete \"" + title + "\"", true};
				changed();
				return {"Deleted the scheduled job \"" + title + "\".", false};
			}
			if (action == "enable" || action == "disable") {
				const bool on = (action == "enable");
				if (!schedule::SetEnabled(job.path, on))
					return {"error: could not change \"" + title + "\"", true};
				changed();
				return {std::string(on ? "Enabled" : "Disabled")
				        + " \"" + title + "\"."
				        + (on ? " Its clock restarts now, so the next run is "
				                "one full interval away." : ""), false};
			}
			if (action == "run_now") {
				// The dispatcher lives in the window: only it can claim the
				// assignee's session. Posting keeps that on the window
				// thread, where the tab pointers are known good.
				BMessage run(gui::MSG_SCHEDULE_RUN_NOW);
				run.AddString("path", job.path.c_str());
				caller->Target().SendMessage(&run);
				return {"Running \"" + title + "\" now. Its schedule is "
				        "unchanged; the result lands on the board as usual.",
				        false};
			}
			if (action == "update") {
				std::string done;
				if (const std::string p = input.value("prompt", std::string{});
				    !p.empty()) {
					if (!schedule::SetPrompt(job.path, p))
						return {"error: could not rewrite the prompt", true};
					done += "prompt";
				}
				if (const std::string e = input.value("every", std::string{});
				    !e.empty()) {
					const int mins = agents::ParseSchedule(e);
					if (mins <= 0)
						return {"error: \"" + e + "\" is not an interval I "
						        "understand", true};
					if (!schedule::SetInterval(job.path, mins))
						return {"error: could not change the interval", true};
					done += (done.empty() ? "" : ", ");
					done += "interval to " + schedule::FormatEvery(mins);
				}
				// After the interval, never before: SetInterval drops an
				// `at` the new interval cannot carry, and SetAt validates
				// against whatever interval is now on disk.
				if (clearAt) {
					if (!schedule::SetAt(job.path, -1))
						return {"error: could not clear the time of day",
						        true};
					done += (done.empty() ? "" : ", ");
					done += "time of day removed";
				} else if (atMin >= 0) {
					if (!schedule::SetAt(job.path, atMin))
						return {"error: `at` needs an interval of whole days "
						        "(\"daily\", \"2d\", \"weekly\"). Set `every` "
						        "to one in the same call if that is what you "
						        "meant.", true};
					done += (done.empty() ? "" : ", ");
					done += "time of day to " + schedule::FormatTimeOfDay(atMin);
				}
				if (const std::string p = input.value("person", std::string{});
				    !p.empty()) {
					if (!resolves(p))
						return {"error: nothing on this team matches \"" + p + "\". "
						        + whoIsAvailable(), true};
					if (!schedule::SetAssignee(job.path, p))
						return {"error: could not change the assignee", true};
					done += (done.empty() ? "" : ", ");
					done += "assignee to " + p;
				}
				if (const std::string t = input.value("new_title",
				                                      std::string{});
				    !t.empty()) {
					if (!schedule::SetTitle(job.path, t))
						return {"error: could not rename the job", true};
					done += (done.empty() ? "" : ", ");
					done += "renamed to \"" + t + "\"";
				}
				if (clearQuiet) {
					if (!schedule::SetQuietHours(job.path, -1, -1))
						return {"error: could not clear the quiet window",
						        true};
					done += (done.empty() ? "" : ", ");
					done += "quiet window removed";
				} else if (quietFrom >= 0) {
					if (!schedule::SetQuietHours(job.path, quietFrom, quietTo))
						return {"error: could not set the quiet window", true};
					done += (done.empty() ? "" : ", ");
					done += "quiet " + schedule::FormatTimeOfDay(quietFrom)
					      + "-" + schedule::FormatTimeOfDay(quietTo);
				}
				if (done.empty())
					return {"error: `update` needs at least one of `prompt`, "
					        "`every`, `person`, `new_title` or a quiet "
					        "window", true};
				changed();
				return {"Updated \"" + title + "\": " + done + ".", false};
			}

			return {"error: unknown action \"" + action + "\". Use create, "
			        "update, enable, disable, delete or run_now.", true};
		});

	// The WriteSkill tool. Role-scoped: a person writes into their own
	// role's library, or the shared one, and cannot touch another role's
	// procedure — the guard below is the whole point of routing this
	// through a hook rather than handing out Write.
	tools::SetSkillHook(
		[=](const std::string& name, const std::string& description,
		    const std::string& body, bool shared) -> tools::ToolResult {
			ChatSession* writer = tl_current;
			if (writer == nullptr)
				return {"error: WriteSkill needs a conversation to write from",
				        true};
			if (writer->ProjectDir().empty())
				return {"error: this window has no project directory, so there "
				        "is no project skill library to write to", true};
			if (!skills::ValidName(name))
				return {"error: \"" + name + "\" is not a usable skill name. "
				        "Use lower-case words joined by hyphens: letters, "
				        "digits, '-' and '_' only.", true};

			// The authoring gate. Reported rather than silently refused:
			// the model is the author and is the only one who can fix
			// these, and only while it still has the context.
			const std::vector<skills::Finding> findings
				= skills::Validate(name, description, body);
			if (skills::HasBlocking(findings))
				return {"error: this skill was not written:\n"
				        + skills::FormatFindings(findings), true};

			const std::string myRole = writer->Role();

			// Refuse to overwrite a skill that belongs to somebody else.
			// Shared skills (no role of their own) are fair game: the
			// instruction to correct a stale procedure you followed has
			// to be actionable, and a shared one is nobody's private
			// property. Another role's is.
			if (const std::optional<skills::Skill> existing = skills::Find(name)) {
				const bool ownedByOther = !existing->role.empty()
					&& !skills::InScopeForRole(*existing, myRole);
				if (ownedByOther)
					return {"error: the skill \"" + name + "\" belongs to the "
					        + existing->role + " role. Ask them to change it, "
					        "or write yours under a different name.", true};
			}

			// `shared` is honoured, but a session with no role of its own
			// can only write shared skills — there is no role to scope to.
			const std::string role = (shared || myRole.empty())
				? std::string() : myRole;

			const std::string dir = skills::SkillsDirFor(writer->ProjectDir());
			const std::string path = skills::Save(dir, name, description,
			                                      role, body);
			if (path.empty())
				return {"error: could not write the skill", true};

			// Reload so the skill is usable in this same turn rather than
			// only after a restart. Scoped to this project's directory
			// rather than the cwd-relative default: a window's project is
			// not necessarily the process working directory. Load() moves
			// this thread's installed set along with it (same project),
			// and the window's node monitor picks the new file up too.
			skills::Load(paths::UserSkillsDir(), dir);

			return {std::string("Saved ") + path + ". Scope: "
			        + (role.empty() ? "shared (every role)" : role)
			        + ". It is invocable now as /" + name + "."
			        + (findings.empty() ? std::string()
			           : "\n\nWorth fixing while you still have the context:\n"
			             + skills::FormatFindings(findings)), false};
		});
}
