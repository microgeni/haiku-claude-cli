// chat_session.cpp — one conversation: settings, history, worker thread.
//
// Extracted from chat_window.cpp (phase 1 of docs/TABS_PLAN.md). The logic
// is unchanged; only its home is. Anything that touches a BView stayed
// behind in the window — this file must never include a view header.

#include "chat_session.h"

#include <utility>

#include "agents.h"
#include "api.h"
#include "config.h"
#include "gui_messages.h"
#include "learn.h"
#include "session_store.h"
#include "tee_sink.h"
#include "telegram.h"
#include "tools.h"

// Cancellation flag shared with the API layer. Still process-global:
// de-globalising it into a per-session atomic is phase 2 of the plan
// (docs/TABS_PLAN.md §4). Safe for now because phase 1 keeps exactly one
// tab per window.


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
}


ChatSession::~ChatSession()
{
	Unregister();

	// Defensive: the owning view is expected to have called Join() already.
	// Never detach — that would leave the worker racing on a freed sink.
	if (fWorker.joinable()) {
		fCancel.store(true, std::memory_order_relaxed);
		fWorker.join();
	}
	delete fSink;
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
	s.role         = fRole;
	s.person       = fPerson;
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
	fRole   = s.role;
	fPerson = s.person;
	if (s.maxTokens > 0)         fMaxTokens    = s.maxTokens;
}


std::string
ChatSession::Label() const
{
	// A person is labelled by who they are, not what was last discussed:
	// the tab strip is narrow and the name is what tells two developers
	// apart. The topic still shows in the tree row beside the name.
	if (!fPerson.empty()) return fPerson;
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
	fSessionPath.clear();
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
}


// ─────────────────────────────────────────────────────────────────────────
// Turn lifecycle
// ─────────────────────────────────────────────────────────────────────────

// A normal user turn. Seeds the worker-owned array from canonical history
// and appends this turn's user message — plain text, or a multimodal block
// array when images were dropped.
void
ChatSession::StartTurn(const std::string& userText)
{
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

	_Spawn();
}


// /compact: ask Claude to persist file summaries via WriteAttr and then
// summarise the conversation. Same wording as the CLI (commands.cpp) so
// both front-ends behave identically.
void
ChatSession::StartCompact()
{
	fPendingUserText.clear();
	fPendingAssistantText.clear();

	fWorkerMessages = fMessages;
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

	_Spawn();
}


// Shared worker spawn: assumes fWorkerMessages is prepared. Streams the
// reply through a fresh GuiSink and posts MSG_TOKENS / MSG_WORKER_DONE to
// fTarget — the owning tab view, NOT the window. That is what lets a
// background tab keep streaming into its own transcript.
void
ChatSession::_Spawn()
{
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
		// A role's prompt is the persona; the session's own system prompt
		// is the user's extra instructions on top. Same shape as a
		// subagent in api.cpp: agent body first, then the specifics. A
		// role that no longer resolves (definition deleted) degrades to
		// the plain prompt rather than failing the turn.
		std::string base = fSystemPrompt;
		if (!fRole.empty()) {
			if (const agents::Agent* agent = agents::Find(fRole)) {
				if (!agent->prompt.empty())
					base = agent->prompt
					     + (fSystemPrompt.empty() ? "" : "\n\n" + fSystemPrompt);
			}
		}
		systemPrompt = config::ComposeSystem(base, effectiveDir);
	}
	const BMessenger   target       = Target();
	// Captured by value so the worker's tool sandbox is this session's
	// working directory even if the user edits the setting mid-turn.
	const std::string  workingDir   = effectiveDir;
	// The role's tool allow-list, resolved on the owning thread like the
	// prompt above: a role that no longer resolves gives an empty list,
	// which means "all tools" — the same degradation as its prompt.
	std::vector<std::string> allowedTools;
	if (!fRole.empty()) {
		if (const agents::Agent* agent = agents::Find(fRole))
			allowedTools = agents::ToolAllowList(*agent);
	}

	fSink = new gui::GuiSink(target);
	gui::GuiSink* sink = fSink;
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
	fWorker = std::thread([this, auth, model, maxTokens, systemPrompt, sink,
	                       remote, promptText, target, workingDir, planMode,
	                       allowedTools]() {
		// Anchor tool execution to THIS session's working directory. The
		// context is thread-local, so two tabs running turns at once each
		// get their own sandbox root instead of sharing the process cwd
		// (docs/TABS_PLAN.md §4).
		tools::ScopedContext toolContext({workingDir, &fTodos, allowedTools});
		// Route every interruption check in api:: to THIS session's flag,
		// so Stop in one tab cannot cancel a turn in another — and so
		// starting a turn here cannot clear another tab's pending cancel.
		api::ScopedCancelFlag cancelScope(&fCancel);
		// Plan mode gates which tools are even advertised to the model, so
		// it must be this session's value on the worker too.
		api::ScopedPlanMode planScope(planMode);
		fCancel.store(false, std::memory_order_relaxed);

		// With no remote, the active sink is just the GuiSink. With remote
		// active, tee the GuiSink and a TelegramSink so the turn appears on
		// both surfaces. AcquireTurn() serialises against the remote poll
		// loop so a phone turn and a GUI turn never run concurrently.
		std::unique_ptr<telegram::TelegramSink> tgSink;
		std::unique_ptr<TeeSink>                tee;
		OutputSink* active = sink;

		if (remote && remote->PrimaryUserId() != 0) {
			remote->AcquireTurn();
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

		if (remote) {
			if (tgSink) tgSink->EndMessage();
			remote->ReleaseTurn();
		}

		BMessage tokMsg(gui::MSG_TOKENS);
		tokMsg.AddInt32("input",  result.input_tokens);
		tokMsg.AddInt32("output", result.output_tokens);
		tokMsg.AddInt32("max",    maxTokens);
		tokMsg.AddBool("ok", result.exit_code == 0);
		BMessenger t(target);
		t.SendMessage(&tokMsg);
		t.SendMessage(gui::MSG_WORKER_DONE);
	});
	// NOTE: do NOT detach — joined in Join() so fSink is never freed while
	// the worker still holds it.
}


void
ChatSession::Cancel()
{
	if (!fWorkerRunning.load()) return;
	fCancel.store(true, std::memory_order_relaxed);
	// The view's MSG_WORKER_DONE handler restores the idle state.
}


void
ChatSession::Join()
{
	fWorkerRunning.store(false);
	if (fWorker.joinable()) fWorker.join();
	delete fSink;
	fSink = nullptr;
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
	if (fMessages.empty() && fPerson.empty()) return;
	const std::string saved = session::Save(
		fSessionPath,
		// A person with nothing discussed yet is filed under their name,
		// which also seeds a readable filename slug.
		fConvTopic.empty() ? (fPerson.empty() ? "Untitled" : fPerson)
		                   : fConvTopic,
		fModel,
		fTurnCount,
		fMessages,
		Settings());
	if (!saved.empty())
		fSessionPath = saved;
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

	fSessionPath = path;
	return true;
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
