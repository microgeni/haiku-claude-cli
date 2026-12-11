#ifndef HAIKU_CLAUDE_CLI_CHAT_SESSION_H
#define HAIKU_CLAUDE_CLI_CHAT_SESSION_H

#include <atomic>
#include <memory>
#include <mutex>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <Message.h>
#include <Messenger.h>

#include <nlohmann/json.hpp>

#include "agents.h"
#include "api.h"
#include "config.h"
#include "gui_sink.h"
#include "tools.h"
#include "session_store.h"

namespace telegram { class RemoteControl; }

// ─────────────────────────────────────────────────────────────────────────────
// ChatSession — one conversation. No BView, no window, no pixels.
//
// This is the "model" half of the old ChatWindow: the conversation itself,
// the per-session settings, the token accounting, and the worker thread that
// talks to the API. It knows how to reach its view only through fTarget, a
// BMessenger — which is what lets a session stream into a background tab, and
// (later) survive being moved to a different window.
//
// Threading contract (unchanged from the old ChatWindow, just relocated):
//   • The worker thread is spawned by StartTurn() and mutates fWorkerMessages
//     in place. The owning thread must not touch fWorkerMessages until
//     Join() has returned.
//   • Every event the worker produces is marshalled to fTarget by the
//     GuiSink; nothing on the worker thread touches a BView.
//   • fMessagesMutex guards fMessages against the Telegram poller thread,
//     which snapshots history through the registry provider.
//
// Ownership: a ChatSession is owned by its ChatTabView (see chat_tab_view.h),
// so the session travels with the view when a tab is moved between windows.
// ─────────────────────────────────────────────────────────────────────────────
class ChatSession {
public:
	ChatSession(const config::Auth& auth, const std::string& model,
	            int maxTokens, const std::string& systemPrompt,
	            const std::string& workingDir);
	~ChatSession();

	ChatSession(const ChatSession&)            = delete;
	ChatSession& operator=(const ChatSession&) = delete;

	// ── Event target ─────────────────────────────────────────────────────
	// Where streamed events are delivered. Set by the owning ChatTabView
	// once it is attached to a looper, and re-pointed if the tab moves to
	// another window (phase 6). Guarded because the worker reads it.
	void       SetTarget(const BMessenger& target);
	BMessenger Target() const;

	// ── Per-session settings ─────────────────────────────────────────────
	// These are exactly session_store::SessionSettings plus notification
	// preferences, so they round-trip through a .session file unchanged.
	const std::string& Model() const          { return fModel; }
	void  SetModel(const std::string& m)      { fModel = m; }
	const std::string& SystemPrompt() const   { return fSystemPrompt; }
	void  SetSystemPrompt(const std::string& s) { fSystemPrompt = s; }
	// The directory explicitly chosen for THIS conversation. Empty means
	// "inherit the app-wide project directory" — see EffectiveWorkingDir.
	const std::string& WorkingDir() const     { return fWorkingDir; }
	void  SetWorkingDir(const std::string& d) { fWorkingDir = d; }

	// The role (agent name, see agents.h) this conversation is held in.
	// Empty = unassigned. The agent's prompt is prepended to the system
	// prompt at request time (see StartTurn), so the session's own
	// SystemPrompt stays the user's extra instructions, not a copy of the
	// role text — a role can be re-edited and every conversation in it
	// picks the change up on its next turn.
	//
	// Role, Person and SessionPath are read from OTHER threads (a
	// colleague's Ask, the board runner) while the window thread may be
	// renaming or re-filing the session, so they are returned by value
	// under fIdentityMutex rather than as references into a string that
	// can be reallocated mid-read.
	std::string Role() const;
	void  SetRole(const std::string& r);

	// The team member this conversation IS. A person is a long-lived
	// conversation held in a role: their memory is this transcript. Empty
	// for a conversation that is not a person (unassigned, or in a role
	// but started before people existed).
	std::string Person() const;
	void  SetPerson(const std::string& p);

	// ── Team: delegated turns ────────────────────────────────────────────
	// Run one turn in THIS session on behalf of another team member, on
	// the calling thread (the asker's worker), with this session's own
	// persona, model, sandbox and allow-list. Permission prompts appear in
	// this session's tab; the finished exchange is appended to its history
	// and rendered there, marked as coming from `from`. Returns false with
	// `error` set if the request failed.
	//
	// The caller MUST have claimed the session first (Claim() or
	// ClaimLive()); the claim is what keeps the session alive while this
	// runs on a thread that does not own it. RunDelegatedTurn releases the
	// claim as its very last touch of `this`, on every exit path.
	// `progressPath` and `progressTarget` are optional: when the turn is a
	// board task, the sink reports each finished tool call to the window
	// as MSG_TASK_PROGRESS so the card can show how far it has got. A
	// plain Ask supplies neither and reports nothing.
	bool RunDelegatedTurn(const std::string& from, const std::string& request,
	                      std::string* reply, std::string* error,
	                      const std::string& progressPath = std::string(),
	                      BMessenger progressTarget = BMessenger());

	// ── Lifetime across threads: claim and retire ────────────────────────
	// A session is owned by its tab and destroyed on the window thread;
	// a delegated turn runs on some OTHER thread. Claim and Retire are
	// the two halves of the handshake that keeps them apart, and both
	// run under the one process-wide live-list lock, so exactly one wins:
	//
	//   Claim()   — mark this session as taken for a delegated turn.
	//               False if it is busy, already claimed, or retired.
	//               Call only while the pointer is known valid (on the
	//               owning window thread).
	//   ClaimLive(path) — find a live session by its file and claim it
	//               in the same critical section, so the pointer is never
	//               held unclaimed. Safe from any thread. `busy` is set
	//               when the session is live but could not be claimed.
	//   Retire()  — about to be destroyed: leave the live list so no
	//               thread can find it again. False (and nothing changes)
	//               while a delegated turn holds it; the caller must not
	//               destroy it then.
	//   RetireAll — the same for a whole window, all-or-nothing.
	bool Claim();
	static ChatSession* ClaimLive(const std::string& sessionPath, bool* busy);
	bool Retire();
	// Give back a claim that will NOT be used (the work could not be
	// started after all). RunDelegatedTurn releases its own.
	void ReleaseClaim() { fDelegated.store(false); }
	// This session's cancel flag, for a delegated turn run on another
	// thread that should stop when this tab's Stop is pressed.
	std::atomic<bool>& CancelFlag() { return fCancel; }
	static bool RetireAll(const std::vector<ChatSession*>& sessions);

	// True when any live session in the process has a turn running — its
	// own or a colleague's. Safe from any thread (the live-list lock), so
	// the application can ask before a restart without locking windows.
	static bool AnyBusy();

	// The session whose turn is running on the calling thread, or null.
	static ChatSession* CurrentOnThread();

	// Install the Ask/Assign tools' roster and handlers
	// (tools::SetTeamHooks). Called once at GUI startup; the CLI never
	// calls it and so never offers them.
	static void InstallTeamHooks();

	// Board delivery. A note is something this person should hear about
	// on their next turn — "Anna finished: …" — without being interrupted
	// now. Prepended to the next StartTurn's user text, then cleared.
	void AddNote(const std::string& note);
	bool HasNotes() const { return !fNotes.empty(); }

	// The app-wide default, pushed in by the window from the GUI prefs.
	// Not persisted per-session: it is a preference, not conversation state.
	const std::string& ProjectDir() const     { return fProjectDir; }

	// Whether this conversation is part of a TEAM.
	//
	// Pushed by the owning window from its mode (ChatWindow::_SetTeamMode).
	// False withdraws the team tools — Ask, Assign, Report, StartTask with
	// a person, Schedule and ScheduleList — because a Simple window has no
	// sidebar, no board and no schedule view, so work handed to a colleague
	// or filed on the board would land somewhere the user cannot look.
	void SetTeamMode(bool team)                { fTeamMode = team; }
	bool TeamMode() const                      { return fTeamMode; }
	void  SetProjectDir(const std::string& d) { fProjectDir = d; }

	// Where this session actually works. THE single source of truth: it
	// feeds both the tool sandbox (tools::Context) and the "Working
	// directory:" line in the system prompt. Resolving those two
	// independently is exactly how the model gets told one directory while
	// the tools use another. Empty = use the process cwd.
	std::string EffectiveWorkingDir() const
		{ return config::ResolveWorkingDir(fWorkingDir, fProjectDir); }
	int   MaxTokens() const                   { return fMaxTokens; }
	void  SetMaxTokens(int n)                 { fMaxTokens = n; }

	// Plan mode is per-session: planning in one tab must not disarm the
	// tools in another (docs/TABS_PLAN.md §4). Seeded from the process
	// default so a config- or CLI-set plan mode still applies.
	bool  PlanMode() const                    { return fPlanMode; }
	void  SetPlanMode(bool on)                { fPlanMode = on; }

	bool  NotificationsEnabled() const        { return fNotificationsEnabled; }
	void  SetNotificationsEnabled(bool on)    { fNotificationsEnabled = on; }
	int   NotifyMinSeconds() const            { return fNotifyMinSec; }
	void  SetNotifyMinSeconds(int s)          { fNotifyMinSec = s; }

	session::SessionSettings Settings() const;
	void ApplySettings(const session::SessionSettings& s);

	// The model this session was constructed with (from config.json / CLI).
	// When it differs from the built-in default the user has pinned a model,
	// so the auto-saved GUI last-model must not override it.
	const std::string& ConfigModel() const    { return fConfigModel; }

	// Credentials are fixed for the lifetime of the session; the window
	// needs read access for things like the diagnostics report.
	const config::Auth& Auth() const          { return fAuth; }

	// ── Conversation ─────────────────────────────────────────────────────
	// Callers that iterate or mutate must hold MessagesMutex(): the
	// Telegram poller can snapshot concurrently.
	nlohmann::json&       Messages()          { return fMessages; }
	const nlohmann::json& Messages() const    { return fMessages; }
	std::mutex&           MessagesMutex()     { return fMessagesMutex; }

	int  TurnCount() const                    { return fTurnCount; }
	void SetTurnCount(int n)                  { fTurnCount = n; }
	const std::string& Topic() const          { return fConvTopic; }
	void SetTopic(const std::string& t)       { fConvTopic = t; }

	// A short label for the tab and for Telegram's /sessions list:
	// the conversation topic, or "Session N" before the first turn.
	std::string Label() const;

	// ── Token accounting ─────────────────────────────────────────────────
	int  InputTokens() const                  { return fInputTokens; }
	int  OutputTokens() const                 { return fOutputTokens; }
	void AddTokens(int in, int out);
	void ResetTokens();

	// ── Turn lifecycle ───────────────────────────────────────────────────
	// StartTurn builds the outgoing messages array and spawns the worker.
	// The three entry points differ only in how the array is composed;
	// they share _Spawn().
	// Busy while its own worker runs OR while a colleague's Ask is running
	// a turn in it (RunDelegatedTurn), so the user cannot start a turn on
	// top of one.
	bool IsBusy() const  { return fWorkerRunning.load() || fDelegated.load(); }

	// True while a COLLEAGUE's turn is running in this session — someone
	// else's thread is executing RunDelegatedTurn() on this object right
	// now. Distinct from IsBusy() because the consequence is different:
	// a session's own turn can be cancelled and joined on the way out,
	// but a delegated one cannot be stopped from here (it observes the
	// ASKER's cancel flag, on the asker's thread), so destroying this
	// session while it is true pulls the object out from under a live
	// call. The close path must refuse, not confirm.
	bool IsDelegated() const { return fDelegated.load(); }

	// ── Attention: "waiting on you" ──────────────────────────────────────
	// Orthogonal to IsBusy(), and deliberately NOT folded into it
	// (docs/TABS_PLAN.md §13.4a). While a prompt is outstanding the worker
	// is parked in sem_wait, so fWorkerRunning is still true and every
	// "refuse a second turn" guard keeps working untouched. This axis says
	// only *why* the session is stalled: it needs an answer from the user.
	//
	// An enum rather than a bool because AskChoice shares the sink's
	// semaphore with AskPermission and has the identical deferral path —
	// covering only one of the two doors would just move the bug.
	enum class Awaiting { kNone, kPermission, kChoice };

	Awaiting AwaitingInput() const { return fAwaiting.load(); }
	void SetAwaitingInput(Awaiting a) { fAwaiting.store(a); }
	bool IsAwaitingInput() const { return fAwaiting.load() != Awaiting::kNone; }

	// The deferred prompt, parked here when it arrives for a tab that is
	// not in front. Presented when that tab is next selected. Only ever
	// touched on the window thread, so it needs no lock.
	BMessage& PendingPrompt()             { return fPendingPrompt; }
	const BMessage& PendingPrompt() const { return fPendingPrompt; }
	void ClearPendingPrompt()             { fPendingPrompt.MakeEmpty(); }

	// ── Team ─────────────────────────────────────────────────────────────
	// The project's roles. Handed in by the owning window so the session
	// resolves its role against ITS project rather than whichever window
	// loaded a process-wide registry last. Falls back to the snapshot for
	// its own project directory when nothing was set, which keeps a
	// session created outside a window (the CLI, tests) working.
	void SetAgents(agents::RegistryPtr r);
	agents::RegistryPtr Agents() const;

	void StartTurn(const std::string& userText);
	void StartCompact();                       // summarise + replace context
	void StartLearn(const std::string& prompt); // distil a SKILL.md
	// Resend the user message a "prompt is too long" rejection held back,
	// now on top of the compacted history. False when there is none.
	bool StartRetry();
	bool HasRetry() const                     { return !fRetryMessage.is_null(); }
	void DropRetry()                          { fRetryMessage = nullptr; }

	// Ask the in-flight turn to stop. Does not block; MSG_WORKER_DONE
	// still arrives. Genuinely per-session now: it sets THIS session's
	// flag, which the worker installed via api::ScopedCancelFlag, so Stop
	// in one tab cannot cancel a turn running in another
	// (docs/TABS_PLAN.md §4).
	void Cancel();

	// Join the worker and destroy the sink. Called from the tab's
	// MSG_WORKER_DONE handler, and defensively from the destructor.
	void Join();

	// What CommitTurn() did, so the view can render the right notice
	// without needing to know about compaction rules.
	enum class TurnOutcome {
		kNormal,         // history adopted from the worker (or rebuilt)
		kCompacted,      // context replaced by the summary
		kCompactFailed,  // compact turn failed; history left untouched
		kTooLong,        // rejected as too long; message held for a retry
	};

	// Adopt the worker's mutated array as the canonical history, bump the
	// turn counter, and clear the pending buffers. Called after Join().
	TurnOutcome CommitTurn();

	nlohmann::json& WorkerMessages()          { return fWorkerMessages; }
	gui::GuiSink*   Sink() const              { return fSink; }

	// Set from the MSG_TOKENS handler: true when the API call reported
	// success, so CommitTurn() knows whether to adopt the worker's array.
	void SetTurnCommitted(bool committed);
	bool TurnCommitted() const                { return fTurnCommitted; }

	// Also from MSG_TOKENS: how full the context was on the turn's last
	// model call, and whether the API refused the request as too long.
	void SetTurnContext(int contextTokens, bool tooLong)
		{ fContextTokens = contextTokens; fTooLong = tooLong; }
	int  ContextTokens() const                { return fContextTokens; }

	bool CompactPending() const               { return fCompactPending; }
	bool LearnPending() const                 { return fLearnPending; }
	void SetLearnPending(bool on)             { fLearnPending = on; }
	void ClearPendingFlags();

	// Wipe the conversation back to "new chat" state: history, topic,
	// session path, pending images, tokens and turn count. Settings
	// (model, workdir, system prompt) are deliberately kept.
	void Reset();

	// ── Pending input for the next turn ──────────────────────────────────
	void SetPendingUserText(const std::string& t) { fPendingUserText = t; }
	std::string& PendingUserText()                { return fPendingUserText; }
	std::string& PendingAssistantText()           { return fPendingAssistantText; }

	// Images dropped for the next turn: { media_type, base64 }. Drained
	// when the turn launches.
	std::vector<std::pair<std::string, std::string>>& PendingImages()
		{ return fPendingImages; }

	// ── Persistence ──────────────────────────────────────────────────────
	std::string SessionPath() const;
	void SetSessionPath(const std::string& p);
	void Save();                               // write to BFS
	bool Load(const std::string& path);        // restore messages + settings

	// ── Remote control (Telegram) ────────────────────────────────────────
	// The poller is owned by the window (phase 1 keeps that as-is); the
	// session only needs a borrowed pointer so a locally typed turn can be
	// mirrored to the phone. See docs/TABS_PLAN.md §9.5.
	void SetRemote(telegram::RemoteControl* r) { fRemote = r; }

	// Registry id used by Telegram's /sessions and by notification
	// click-to-focus (docs/TABS_PLAN.md §6.3). Monotonic, never reused.
	int  RegistryId() const                   { return fRegistrySessionId; }
	void SetRegistryId(int id)                { fRegistrySessionId = id; }

	// Join/leave the process-wide session registry. Register() is
	// idempotent and is order-independent with respect to SetTarget():
	// the registry appender reads Target() at send time rather than
	// capturing it, so it follows the session if the tab is moved.
	void Register();
	void Unregister();

private:
	void _Spawn();   // shared worker launch used by all three StartX()
	// What Task/StartTask sub-agents inherit from this session's turns —
	// see the definition.
	std::function<std::string()> _InheritedSystemComposer(
		const std::string& workingDir) const;
	// The body of RunDelegatedTurn, run with the claim held.
	bool _DelegatedTurn(const std::string& from, const std::string& request,
	                    std::string* reply, std::string* error,
	                    const std::string& progressPath,
	                    BMessenger progressTarget);

	// The system prompt base for this session: the role's persona (if the
	// role resolves) with the session's own prompt appended as the user's
	// extra instructions, else just the session prompt. Used by both a
	// normal turn and a delegated one so the two can never drift.
	std::string _RoleSystemPrompt() const;
	// The role's tool allow-list; empty (= all) when there is no role or
	// its definition has gone — the same degradation as the prompt.
	std::vector<std::string> _AllowedTools() const;

	// ── Settings ─────────────────────────────────────────────────────────
	config::Auth   fAuth;
	std::string    fModel;
	std::string    fConfigModel;
	int            fMaxTokens;
	std::string    fSystemPrompt;
	std::string    fWorkingDir;
	std::string    fRole;
	std::string    fPerson;
	std::vector<std::string> fNotes;   // board deliveries pending for the next turn
	bool           fNotificationsEnabled = true;
	int            fNotifyMinSec         = 5;

	// ── Conversation ─────────────────────────────────────────────────────
	nlohmann::json fMessages;
	mutable std::mutex fMessagesMutex;
	int            fTurnCount = 0;
	std::string    fConvTopic;
	std::string    fSessionPath;

	int            fInputTokens  = 0;
	int            fOutputTokens = 0;

	// ── Worker ───────────────────────────────────────────────────────────
	mutable std::mutex  fTargetMutex;
	BMessenger          fTarget;
	std::thread         fWorker;
	std::atomic<bool>   fWorkerRunning { false };
	std::atomic<bool>   fDelegated     { false };   // a colleague's turn runs here
	// Set by Retire(): the session has left the live list and is about to
	// be destroyed. Guarded by the live-list lock, not atomic on its own.
	bool                fRetired = false;
	// Guards fRole, fPerson, fSessionPath and fAgents — the fields other
	// threads read. Writers are the window thread; see Role().
	mutable std::mutex  fIdentityMutex;

	// "Waiting on you" — see the Awaiting enum above. Atomic because the
	// tree and tab strip read it while the worker thread is parked.
	std::atomic<Awaiting> fAwaiting { Awaiting::kNone };
	BMessage              fPendingPrompt;   // deferred prompt, window thread only

	// This session's TodoWrite/TodoRead checklist. Handed to the worker
	// through tools::Context so two tabs cannot overwrite each other's
	// plan (docs/TABS_PLAN.md §4). Only ever touched on the worker
	// thread, between _Spawn() and Join().
	std::vector<tools::Todo> fTodos;

	// Per-session plan mode; installed around prompt composition and the
	// worker via api::ScopedPlanMode.
	// Seeded from the process default (config.json / CLI --plan) so a
	// pre-set plan mode still applies to the first session.
	bool                fPlanMode = api::g_plan_mode.load();

	// App-wide default working directory (GUI preference). See ProjectDir.
	std::string         fProjectDir;
	// See SetTeamMode. Defaults true so nothing changes for a caller that
	// never sets it — the CLI, and the tests.
	bool                fTeamMode = true;

	// This project's roles; see SetAgents(). Mutable so the lazy fallback
	// in Agents() can memoise from a const method.
	mutable agents::RegistryPtr fAgents;

	// This session's cancel flag. The worker installs it for the duration
	// of a turn (api::ScopedCancelFlag) so every interruption check inside
	// api:: resolves to this session rather than the process global.
	std::atomic<bool>   fCancel { false };
	// Two pointers, deliberately. fOwnedSink is the heap GuiSink this
	// session allocated in _Spawn() and is the ONLY one it may delete.
	// fSink is merely the sink currently active: during a delegated turn
	// RunDelegatedTurn() repoints it at a DelegateSink living on the
	// ASKER's stack, so that the tab delivers permission replies to the
	// colleague answering here. Deleting whatever fSink happened to point
	// at is what handed a stack address to free() and killed the app with
	// "bogus pointer" whenever a colleague's tab was closed mid-answer.
	gui::GuiSink*       fSink      = nullptr;   // active; may be borrowed
	gui::GuiSink*       fOwnedSink = nullptr;   // owned; the one to delete
	nlohmann::json      fWorkerMessages;
	std::string         fPendingUserText;
	std::string         fPendingAssistantText;
	std::vector<std::pair<std::string, std::string>> fPendingImages;
	bool                fTurnCommitted  = false;
	bool                fCompactPending = false;
	bool                fLearnPending   = false;
	bool                fTooLong        = false;
	int                 fContextTokens  = 0;
	nlohmann::json      fRetryMessage;          // null = nothing to resend

	telegram::RemoteControl* fRemote = nullptr;   // borrowed, may be null
	int                      fRegistrySessionId = 0;
};

#endif // HAIKU_CLAUDE_CLI_CHAT_SESSION_H
