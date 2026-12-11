#ifndef HAIKU_CLAUDE_CLI_CHAT_TAB_VIEW_H
#define HAIKU_CLAUDE_CLI_CHAT_TAB_VIEW_H

#include <memory>
#include <string>
#include <vector>

#include <Button.h>
#include <GroupView.h>
#include <MessageRunner.h>
#include <ScrollView.h>
#include <StringView.h>
#include <TextControl.h>
#include <TextView.h>
#include <View.h>

#include <nlohmann/json.hpp>

#include "chat_session.h"
#include "code_styler.h"
#include "gui_sink.h"
#include "gui_views.h"
#include "md_renderer.h"

class BSplitView;
class ChatWindow;

// ─────────────────────────────────────────────────────────────────────────────
// ChatTabView — the contents of one tab: everything between the menu bar and
// the bottom of the window.
//
//   ┌──────────────────────────────────┐
//   │  [output BTextView + scrollbar]  │   ← transcript
//   ├──────────────────────────────────┤
//   │  [spinner strip]  [↓ jump]       │
//   ├──────────────────────────────────┤
//   │  [token bar 14px]                │
//   ├──────────────────────────────────┤
//   │  [find bar — hidden by default]  │
//   ├──────────────────────────────────┤
//   │  [input BTextView]  [Send/Stop]  │
//   └──────────────────────────────────┘
//
// This is the "view" half of the old ChatWindow. Critically it is a BHandler,
// so a session's GuiSink targets BMessenger(tabView) rather than the window:
// a background tab keeps streaming into its own transcript, and no routing
// logic is needed to work out which tab a chunk belongs to.
//
// MessageReceived here handles the streaming protocol (MSG_CHUNK, MSG_TOOL_*,
// MSG_ASK_PERM, MSG_WORKER_DONE, …) and the per-tab UI commands (send,
// cancel, find, zoom). Window chrome — menus, settings, session browser,
// export panels — stays in ChatWindow and is forwarded to the front tab.
//
// Ownership: the tab view owns its ChatSession, so both travel together when
// a tab is moved between windows. The GTabView owns the tab view itself (as a
// card in its BCardView) and deletes it on tab close.
// ─────────────────────────────────────────────────────────────────────────────
class ChatTabView : public BView {
public:
	// Phase 1b step 1 takes only the styler: the widgets and layout move
	// first, the session and the streaming handlers in the next step.
	explicit ChatTabView(styling::CodeStyler* styler);
	~ChatTabView() override;

	void AttachedToWindow() override;
	void MessageReceived(BMessage* msg) override;
	void FrameResized(float w, float h) override;

	ChatSession* Session() const { return fSession.get(); }

	// The person's picture changed on disk (the avatar picker wrote a new
	// one). Nothing about the session's name, role or path moved, so the
	// identity bar has no way to notice on its own.
	void ReloadAvatar();

	// Re-read the person, role and session path from the session into the
	// identity bar. Cheap and idempotent; call it whenever the tab's
	// identity can have changed behind its back.
	void RefreshIdentity();

	// Take ownership of the conversation. Called once by ChatWindow right
	// after the tab is built. The session travels with the view, so a tab
	// moved to another window keeps its history and its worker (phase 6).
	void AdoptSession(std::unique_ptr<ChatSession> session);

	// Derived layout floors, computed in _BuildLayout while the local
	// container views are still in scope. The window adds the menu bar and
	// frame slack to reach the window minimum.
	float MinContentWidth() const  { return fMinContentW; }
	float MinContentHeight() const { return fMinContentH; }

	// Label shown on the GTab; derived from the session topic.
	std::string TabLabel() const;

	// The transcript label for the model's side of the conversation:
	// "claude ▸ " for a plain chat, the person's name for a team member —
	// you are talking to Anna, and the transcript should say so.
	std::string _AssistantLabel() const;

	// True while a turn is streaming — the window consults this before
	// closing a tab or the window (docs/TABS_PLAN.md §9.2).
	bool IsBusy() const;

	// True while a colleague's Ask is running in this tab's session; see
	// ChatSession::IsDelegated(). The tab cannot be closed in this state.
	bool IsDelegated() const;

	// Cancel + join the worker. MUST complete before this view is
	// destroyed, or the worker streams into a dead handler.
	void Shutdown();

	// ── Commands forwarded from the window (menu items / shortcuts) ──────
	void SendTurn();
	void CancelTurn();
	void NewChat();                    // cancel + clear + reset the session
	void ClearOutput();
	void ToggleFindBar();
	void CloseFindBar();
	void FindNext(bool forward);
	void ResetFindMatch() { fFindMatchStart = -1; }   // find-as-you-type
	void Zoom(int delta);              // +1 in, -1 out, 0 reset
	float ZoomFactor() const { return fZoomFactor; }
	void  SetZoomFactor(float z);
	void ToggleInput();
	bool InputVisible() const;
	// Show or hide the input pane without counting as a user decision.
	// Used to apply the per-role input policy (see
	// ChatWindow::_ApplyInputPolicy): a role that does not take direct
	// input gets no prompt box.
	void SetInputVisible(bool visible);
	// True once the user has toggled the input pane in THIS tab by hand.
	// The role policy then stops managing it — a deliberate Cmd-I must not
	// be undone by the next chrome resync, which happens on every tab
	// switch and every finished turn.
	bool InputOverridden() const { return fInputOverridden; }
	void ScrollToBottom();
	void InsertFileContent(const std::string& path);
	void ExportTranscript(const std::string& path);
	// Replay a saved conversation into this tab. Returns false when the
	// file is missing, empty or unparseable, so a caller restoring tabs can
	// tell the difference between "loaded" and "left blank".
	bool LoadSession(const std::string& path);
	void ShowMarkdownDemo();
	// reason == nullptr: the user asked (menu / Alt+K). Otherwise an
	// automatic compaction, and `reason` is shown instead of "/compact".
	void LaunchCompact(const char* reason = nullptr);
	void LaunchLearn();
	void RunSkill(const std::string& name);
	void AppendRemoteTurn(const BMessage* msg);   // MSG_REMOTE_APPEND

	// ── Restart fidelity (docs/DEV_RELOAD_PLAN.md §3) ────────────────────
	// What a restart should give back beyond the conversation itself: the
	// unsent draft and where the transcript was scrolled to. The position
	// is kept as the character offset of the first visible line, not in
	// pixels, so it survives the text re-wrapping at a different window
	// width or zoom. "At the bottom" is kept separately and wins: it is
	// the case that matters, and LoadSession already ends there.
	std::string InputText() const;
	bool        IsScrolledToBottom() const { return _IsNearBottom(); }
	int32       TopVisibleOffset() const;
	// Apply a saved position once the window has been laid out (the text
	// has no real geometry before that). No-op when atBottom.
	void        RestoreScroll(int32 topOffset, bool atBottom);

	// ── Input box (the window drives these from menus and on quit) ───────
	void   SetInputText(const std::string& text);
	void   FocusInput();
	size_t PromptHistoryCount() const;
	void   ClearPromptHistory();
	void   SavePromptHistory(const std::string& path);
	void   LoadPromptHistory(const std::string& path);

	// ── Layout state the window persists in its prefs ────────────────────
	float InputPaneWeight() const;
	void  SetInputPaneWeight(float weight);

	// Re-fit and repaint the tab's widgets after the window frame changed.
	// inputMarked is the View ▸ Input checkmark, which lives on the
	// window's menu but decides whether a hidden pane should reappear.
	void OnWindowResized(bool inputMarked);

	// ── Status surfaces the window's menus toggle ────────────────────────
	// The menu item and its checkmark are window chrome; the badge and the
	// in-transcript notice are per-tab, so the window calls these.
	void AppendNotice(const std::string& text) { _AppendToolLine(text); }
	void SetLudicrousBadge(bool on);
	void SetPlanBadge(bool on);
	void SetRemoteBadge(bool on);

	// Push the session's model pricing into the token bar.
	void UpdateTokenBarPrice();
	// Rough context size from the history, for a session just loaded
	// from disk where no real count has arrived yet.
	int  _EstimateContextTokens() const;

	// ── Transcript clipboard ─────────────────────────────────────────────
	// The window's Edit menu drives these for the front tab; the
	// transcript's own context menu drives them for the tab clicked in.
	void CopySelection();
	void SelectAllText();
	void CopyTranscriptAsMarkdown();
	bool HasSelection() const;

private:
	void _BuildLayout();

	// ── Output helpers ───────────────────────────────────────────────────
	void _AppendText(const std::string& text);
	void _AppendToolLine(const std::string& text);
	void _ProcessChunk(const std::string& chunk);
	void _FlushCodeBlock();
	bool _IsNearBottom() const;
	void _DismissWelcome();
	void _RefreshIdentity();
	void _SettleScroll(bool wasNearBottom);
	void _ApplyZoom();
	void _RepositionOverlays();

	// ── Turn lifecycle ───────────────────────────────────────────────────
	void _LaunchWorker(const std::string& userText);
	// A fenced code block as it sits in the transcript: the text range it
	// occupies in fOutput, and the raw source that produced it. The range
	// is what turns a right-click into "which block is this", and the raw
	// text is what goes on the clipboard — the rendered runs carry syntax
	// colouring and a language label that nobody wants pasted.
	struct CodeBlock {
		int32       start = 0;
		int32       end   = 0;
		std::string text;
		std::string lang;
	};
	std::vector<CodeBlock> fCodeBlocks;

	// Build and run the transcript's context menu at a right-click.
	void _ShowTranscriptMenu(const BMessage* msg);
	// Index of the code block containing `offset`, or -1.
	int  _CodeBlockAt(int32 offset) const;
	// Put `text` on the system clipboard, replacing its contents.
	static bool _ToClipboard(const std::string& text);

	void _HandlePermRequest(BMessage* msg);
	void _HandleChoiceRequest(BMessage* msg);

	// ── Deferred prompts (docs/TABS_PLAN.md §13.4a) ──────────────────────
	// A permission or choice prompt that arrives for a tab which is not in
	// front is parked on the session instead of being shown, because
	// BAlert::Go() on the window thread stalls the entire window's message
	// loop — the front tab stops streaming and the tab strip stops
	// responding, so the prompt cannot even be reached to be answered.
	//
	// Returns true when the prompt was parked and the caller must return
	// without presenting it. The worker stays blocked either way; that is
	// the state the "waiting on you" badge advertises.
	bool _DeferPromptIfBackground(BMessage* msg, ChatSession::Awaiting kind);

	// Clear the attention state and tell the window to repaint the badge.
	// Called immediately after every reply is delivered to the sink, which
	// is the single place the state can end — so it cannot leak.
	void _ClearAwaitingInput();

	// Present a prompt parked earlier, now that this tab is in front.
	void _PresentPendingPrompt();

	void _OnWorkerDone();
	void _SetBusy(bool busy);

	// ── Inline thinking spinner ──────────────────────────────────────────
	void _SpinnerStart(bool resetClock = true);
	void _SpinnerTick();
	void _SpinnerStop();

	// Ask the window to refresh chrome that depends on session state
	// (title, tab label, settings dialog, model checkmark). Sent rather
	// than called so the tab never holds a ChatWindow* — which keeps
	// detach simple.
	void _NotifyWindowStateChanged();

	// Ask the window to persist this tab's session. The window owns the
	// session browser that has to be refreshed alongside the write.
	void _RequestSessionSave();

	// ── Owned model ──────────────────────────────────────────────────────
	// Null until phase 1b step 2 moves ownership here from ChatWindow.
	std::unique_ptr<ChatSession> fSession;

	// A saved scroll position waiting for layout (RestoreScroll); -1 = none.
	int32 fPendingTopOffset = -1;

	// Derived layout floors (see MinContentWidth/Height).
	float fMinContentW = 360.0f;
	float fMinContentH = 300.0f;

	// ── Widgets (all owned by the view hierarchy) ────────────────────────
	BTextView*      fOutput      = nullptr;
	WelcomeView*    fWelcome     = nullptr;
	BScrollView*    fScroll      = nullptr;
	BButton*        fJumpBtn     = nullptr;
	TokenBar*       fTokenBar    = nullptr;
	// This session's context window, refreshed whenever the model can
	// have changed. Cached rather than derived per turn because it needs
	// a config read for the user's override.
	int             fContextWindow = 200000;
	// Automatic compactions since the user last sent something. Caps the
	// too-long -> compact -> retry -> too-long chain at two rounds.
	int             fAutoCompacts  = 0;
	void            _StartRetry();
	InputView*      fInput       = nullptr;
	BScrollView*    fInputScroll = nullptr;
	InputContainer* fInputHost   = nullptr;
	BButton*        fSend        = nullptr;
	BButton*        fStop        = nullptr;
	BButton*        fClearBtn    = nullptr;
	BGroupView*     fInputPane   = nullptr;
	BGroupView*     fInputBar    = nullptr;
	BSplitView*     fVSplit      = nullptr;

	// ── Find bar ─────────────────────────────────────────────────────────
	BView*         fFindBar        = nullptr;
	BTextControl*  fFindField      = nullptr;
	BStringView*   fFindStatus     = nullptr;
	int32          fFindMatchStart = -1;
	// Set by ToggleInput(): the user has taken charge of this tab's input
	// pane, so the role policy leaves it alone from then on.
	bool           fInputOverridden = false;

	// ── Font zoom ────────────────────────────────────────────────────────
	float          fZoomFactor  = 1.0f;
	float          fAppliedZoom = 1.0f;

	// ── Code-block streaming state ───────────────────────────────────────
	bool           fInCodeBlock = false;
	std::string    fCodeLang;
	std::string    fCodeBuffer;
	std::string    fLineBuffer;

	// ── WebFetch HTML stripping ──────────────────────────────────────────
	bool           fInWebFetch = false;
	bool           fInThinking = false;
	// A colleague is mid-turn in this tab at another tab's request. Kept
	// so the spinner can be restarted between tool calls: a delegated turn
	// streams no text, so nothing else would ever bring it back.
	bool           fDelegateActive = false;
	std::string    fWebFetchBuf;

	// ── Styling ──────────────────────────────────────────────────────────
	// The styler is shared and owned by the window (one theme per app);
	// the renderer is per-tab because it binds to this tab's fOutput.
	styling::CodeStyler* fStyler     = nullptr;   // borrowed
	md::MdRenderer*      fMdRenderer = nullptr;   // owned
	std::vector<BView*>  fCodeViews;

	// ── Spinner ──────────────────────────────────────────────────────────
	BMessageRunner* fSpinnerTimer  = nullptr;
	BStringView*    fSpinnerView   = nullptr;
	bool            fSpinnerActive = false;
	int             fSpinnerStep   = 0;
	int             fSpinnerVerb   = 0;
	bigtime_t       fSpinnerStart  = 0;

	// ── Turn timing ──────────────────────────────────────────────────────
	bigtime_t       fTurnStartTime = 0;
	int             fToolsUsed     = 0;
};

#endif // HAIKU_CLAUDE_CLI_CHAT_TAB_VIEW_H
