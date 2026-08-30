#ifndef HAIKU_CLAUDE_CLI_CHAT_WINDOW_H
#define HAIKU_CLAUDE_CLI_CHAT_WINDOW_H

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Button.h>
#include <Bitmap.h>
#include <GroupView.h>
#include <ListView.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Messenger.h>
#include <Layout.h>
#include <LayoutUtils.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <Slider.h>
#include <StringView.h>
#include <TextControl.h>
#include <TextView.h>
#include <View.h>
#include <Window.h>

#include <nlohmann/json.hpp>

#include "chat_session.h"
#include "gtab/GTabView.h"
#include "code_styler.h"
#include "config.h"
#include "gui_sink.h"
#include "md_renderer.h"
#include "tool_bar.h"

class BFilePanel;
class BSplitView;
class SessionWindow;

namespace telegram { class RemoteControl; }

// Additional MSG_ codes beyond those in gui_sink.h live in gui_messages.h,
// included here so existing users of "chat_window.h" still see them.
#include "gui_messages.h"

// The custom chat views (InputView, InputContainer, ChatTextView, TokenBar,
// WelcomeView) are declared in gui_views.h (extracted). Included so
// ChatWindow's members and construction sites keep compiling.
#include "gui_views.h"


// ─────────────────────────────────────────────────────────────────────────────
// SettingsDialog is declared in settings_dialog.h (extracted). Included here
// so ChatWindow's fSettings member and construction site keep compiling.
#include "settings_dialog.h"


// ─────────────────────────────────────────────────────────────────────────────
// ClaudeTabView — GTabView subclass hosting one ChatTabView per session.
//
// Its only current job is the auto-hiding tab bar: the strip is hidden while
// a single tab is open (matching Haiku's Terminal and WebPositive's "Show
// tabs if only one page is open"), so a one-tab window looks exactly like the
// pre-tabs window. See docs/TABS_PLAN.md §5.
//
// The affinity is the owning window pointer, which means tabs cannot yet be
// dragged BETWEEN windows — that is phase 6, and needs per-tab state to
// travel with the view. Within a window, reordering already works.
// ─────────────────────────────────────────────────────────────────────────────
class ClaudeTabView : public GTabView {
public:
	ClaudeTabView(const char* name, BWindow* owner);

	// App-global preference (docs/TABS_PLAN.md §5.5). When true the bar is
	// shown even at one tab. Applied live, as WebPositive does.
	void SetAlwaysShowTabBar(bool on);
	bool AlwaysShowTabBar() const { return fAlwaysShowTabBar; }

protected:
	void OnTabAdded(GTab* tab, BView* view) override;
	void OnTabRemoved(GTab* tab) override;

private:
	void _UpdateTabBarVisibility();

	bool fAlwaysShowTabBar = false;
};


// ─────────────────────────────────────────────────────────────────────────────
// ChatWindow — the main application window.
//
// Layout (simplified):
//
//   ┌──────────────────────────────────┐
//   │  [output BTextView + scrollbar]  │
//   │                                  │
//   ├──────────────────────────────────┤
//   │  [token bar 14px]                │
//   ├──────────────────────────────────┤
//   │  [spinner] [input BTextView]  [Send  ]
//   │                               [Clear ]
//   └──────────────────────────────────┘
//   (Settings opens as a separate dialog window via File ▸ Settings.
//    The model picker lives inside that dialog.)
//
// Worker thread and message protocol:
//   Worker calls api::SendWithTools with a GuiSink. The sink marshals
//   all events to the main thread via BMessenger::SendMessage (non-blocking).
//   AskPermission is the sole blocker (semaphore). MessageReceived on the
//   main thread mutates all views — the only thread-safe approach.
// ─────────────────────────────────────────────────────────────────────────────
class ChatWindow : public BWindow {
public:
	ChatWindow(const config::Auth& auth, const std::string& model,
	           int maxTokens, const std::string& systemPrompt,
	           int notifyMinSec = 5,
	           const std::string& workingDir = {},
	           const std::string& initialPrompt = {},
	           bool autoSend = false);
	~ChatWindow() override;

	void MessageReceived(BMessage* msg) override;
	void _RefsReceived(BMessage* msg); // drag-drop / file open handler
	bool QuitRequested() override;
	void FrameResized(float w, float h) override;
	// Re-assert the window's size limits after the base class has shown the
	// window (and the layout has run its first pass). A window-level BLayout
	// otherwise clobbers the limits we set in _BuildLayout with the layout's
	// own computed MinSize, which is too wide and blocks shrinking.
	void Show() override;

private:
	// ── Layout ──────────────────────────────────────────────────────────────
	void _BuildLayout();
	void _BuildMenuBar();       // native BMenuBar (File / Edit / Help)
	void _PopulateModelMenu();
	void _RepositionOverlays();  // floating jump-to-bottom button

	// ── Output helpers ───────────────────────────────────────────────────────
	void _AppendText(const std::string& text);
	void _AppendToolLine(const std::string& text);
	void _ProcessChunk(const std::string& chunk);
	void _FlushCodeBlock();
	void _ScrollToBottom();
	bool _IsNearBottom() const;

	// ── Turn lifecycle ───────────────────────────────────────────────────────
	void _SendTurn();
	void _LaunchWorker(const std::string& userText);
	void _LaunchCompact();       // summarize + replace context, keep scrollback
	void _LaunchLearn();         // Tools > Learn a Skill…: distil a SKILL.md
	void _RefreshSkillMenu();    // rebuild Tools > Skills from disk
	void _RunSkill(const std::string& name);  // expand a skill, send as a turn
	void _HandlePermRequest(BMessage* msg);
	void _HandleChoiceRequest(BMessage* msg);
	void _CancelWorker();
	void _NewChat();
	void _ClearOutput();

	// ── Inline thinking spinner (rendered in the chat transcript) ─────────────
	void _SpinnerStart();        // append the spinner line after "claude ▸"
	void _SpinnerTick();         // rewrite the spinner line in place (per tick)
	void _SpinnerStop();         // erase the spinner line (first token / done)

	// ── Toolbar / UI state ───────────────────────────────────────────────────
	void _SetBusy(bool busy);    // swap Send↔Stop, enable/disable input
	void _UpdateTitle();         // set window title from model + state
	void _UpdateTokenBarPrice(); // push the active model's pricing to the bar
	void _SaveSession();         // fSession->Save() + refresh session list
	void _LoadSession(const std::string& path); // restore a saved session
	void _InsertFileContent(const std::string& path); // drag-drop helper
	void _ShowMarkdownDemo();    // render a rich markdown example into the chat output
	void _ShowDiagnostics();     // open the Help ▸ Diagnostics report window
	void _DismissWelcome();      // hide the startup splash once a turn begins
	void _ExportTranscript(const std::string& path); // write history as Markdown

	// ── Find in conversation (Cmd-F) ──────────────────────────────────────────
	void _ToggleFindBar();              // show/hide + focus the find field
	void _FindNext(bool forward);       // select+scroll to next/prev match (wraps)

	// ── Font zoom (Cmd +/-/0) ──────────────────────────────────────────────────
	void _Zoom(int delta);              // delta: +1 in, -1 out, 0 reset
	void _ApplyZoom();                  // rescale all output runs to fZoomFactor

	// ── Session sidebar ────────────────────────────────────────────────────────
	void _ToggleSessionList();          // show/hide the left session panel
	void _RefreshSessionList();         // repopulate from session::List()
	void _LoadSelectedSession();        // load the highlighted session
	void _DeleteSelectedSession();      // delete the highlighted session (confirm)
	void _RenameSelectedSession();      // rename the highlighted session (prompt)

	// ── Global GUI preferences (persist across launches) ───────────────────────
	void _LoadGuiPrefs();               // restore window frame / zoom / model
	void _SaveGuiPrefs();               // write current frame / zoom / model

	// ── Widgets ─────────────────────────────────────────────────────────────
	BMenuBar*      fMenuBar       = nullptr;  // native top menu bar
	BMenuItem*     fLudicrousItem = nullptr;  // Tools > Ludicrous Mode (checkmark)
	BMenuItem*     fPlanItem      = nullptr;  // Tools > Plan Mode (checkmark)
	BMenuItem*     fRemoteItem    = nullptr;  // Tools > Remote Control (checkmark)
	BMenu*         fSkillMenu    = nullptr;  // Tools > Skills (rebuilt on demand)
	BMenuItem*     fInputItem     = nullptr;  // View > Input (checkmark)
	BTextView*     fOutput        = nullptr;
	WelcomeView*   fWelcome       = nullptr;  // startup splash, collapsed on first turn
	BScrollView*   fScroll        = nullptr;
	BButton*       fJumpBtn       = nullptr;  // "↓" on the spinner row, enabled when needed
	TokenBar*      fTokenBar      = nullptr;
	InputView*     fInput         = nullptr;
	BScrollView*   fInputScroll   = nullptr;  // vertical scrollbar around fInput
	InputContainer* fInputHost    = nullptr;  // Genio TerminalTab-style host for fInputScroll
	BButton*       fSend          = nullptr;  // bottom input pane button column
	BButton*       fStop          = nullptr;  // shown in Send's place while busy
	BMenuField*    fModelField    = nullptr;
	BPopUpMenu*    fModelMenu     = nullptr;
	BButton*       fClearBtn      = nullptr;  // bottom input pane button column
	SettingsDialog* fSettings      = nullptr;

	// ── Bottom input pane + find bar ───────────────────────────────────────────
	BGroupView*    fInputPane     = nullptr;  // bottom split item: find bar + input bar
	BGroupView*    fInputBar      = nullptr;  // bottom strip: input + button toolbar
	BView*         fFindBar       = nullptr;  // hidden container, between chat + input
	BTextControl*  fFindField     = nullptr;  // query input
	BStringView*   fFindStatus    = nullptr;  // "3 / 12" match counter
	int32          fFindMatchStart = -1;      // offset of the current match

	// ── Font zoom ──────────────────────────────────────────────────────────────
	float          fZoomFactor    = 1.0f;     // desired output font multiplier
	float          fAppliedZoom   = 1.0f;     // uniform zoom currently applied to the buffer

	// ── Session window (separate floating window) ────────────────────────────
	SessionWindow* fSessionWindow = nullptr;  // standalone session list (lazy)
	BListView*     fSessionList   = nullptr;  // list inside fSessionWindow
	BSplitView*    fSplit         = nullptr;  // (unused; chat has no sidebar now)
	BSplitView*    fVSplit        = nullptr;  // draggable divider: chat | input pane
	ClaudeTabView* fTabView       = nullptr;  // hosts the session tab(s)

	// Window minimum size (computed in _BuildLayout from the fixed row
	// heights); used to clamp a restored frame so it never starts below
	// the floor that keeps the input bar visible.
	float          fWindowMinW    = 360.0f;
	float          fWindowMinH    = 300.0f;

	// ── Conversation state ───────────────────────────────────────────────────
	// The conversation itself — settings, history, tokens, worker thread —
	// lives in ChatSession (see chat_session.h). In phase 1 the window owns
	// exactly one; in phase 3 each tab owns its own and the window merely
	// forwards to the front tab.
	std::unique_ptr<ChatSession> fSession;

	// ── Code-block streaming state ───────────────────────────────────────────
	bool           fInCodeBlock   = false;
	std::string    fCodeLang;
	std::string    fCodeBuffer;
	std::string    fLineBuffer;

	// ── WebFetch HTML stripping ──────────────────────────────────────────────
	bool           fInWebFetch    = false;
	// True once a thinking chunk has arrived this turn, so the first real
	// text chunk can insert a separator after the dim reasoning block.
	bool           fInThinking    = false;
	std::string    fWebFetchBuf;

	// ── Styling ─────────────────────────────────────────────────────────────
	styling::Theme       fTheme;
	styling::LanguageSet fLangSet;
	styling::CodeStyler* fStyler      = nullptr;
	md::MdRenderer*      fMdRenderer  = nullptr;

	// Code views kept for cleanup.
	std::vector<BView*>  fCodeViews;

	// ── Export transcript ─────────────────────────────────────────────────────
	BFilePanel*    fExportPanel   = nullptr;  // lazily created B_SAVE_PANEL

	// ── Scroll tracking (sticky-scroll) ─────────────────────────────────────
	// No flag is kept: every append site samples _IsNearBottom() before
	// inserting and follows the output only if the user was already at the
	// bottom. The previous fUserScrolled member was never set to true, so
	// every "don't scroll" check passed and appends always jumped to the
	// end — which is what defeated scrolling back to read.

	// ── Spinner timer ────────────────────────────────────────────────────────
	BMessageRunner* fSpinnerTimer  = nullptr;

	// ── Inline thinking spinner state ─────────────────────────────────────────
	// The spinner frame is drawn in fSpinnerView, a fixed-height strip
	// directly below the chat. It is deliberately NOT written into fOutput:
	// rewriting trailing text every 80 ms reflowed the document and fought
	// the scroll position, which made the view jitter during a reply.
	// fSpinnerActive guards the tick. A fresh verb + clock per turn.
	BStringView* fSpinnerView   = nullptr;
	bool       fSpinnerActive = false;
	int        fSpinnerStep   = 0;
	int        fSpinnerVerb   = 0;
	bigtime_t  fSpinnerStart  = 0;

	// ── Turn timing & tool tracking ───────────────────────────────────────────
	bigtime_t       fTurnStartTime        = 0;
	int             fToolsUsed            = 0;

	// ── Worker thread ────────────────────────────────────────────────────────
	// Owned by fSession now; the window only observes it (IsBusy) and
	// joins it via fSession->Join() when MSG_WORKER_DONE arrives.

	// ── Remote control (Telegram bridge) ──────────────────────────────────────
	// The history mutex now lives in ChatSession (fSession->MessagesMutex()),
	// which guards snapshots taken by the poller thread against the window
	// thread that swaps/appends. NOTE: ~ChatWindow explicitly cancels and
	// joins the worker in its body, because fRemote is declared after
	// fSession and would otherwise be destroyed while a running worker
	// still holds a borrowed pointer to it.
	// Background poller that lets allowed Telegram users drive turns on this
	// machine. Null until Tools > Remote Control is enabled. _ToggleRemote()
	// owns the lifecycle; the destructor stops it cleanly.
	std::unique_ptr<telegram::RemoteControl> fRemote;
	void _ToggleRemote();  // Tools > Remote Control: start/stop the poller

	// Extract displayable plain text from an Anthropic message "content"
	// field, which may be a bare string or an array of typed blocks. Used
	// to render Telegram-origin turns into the transcript; non-text blocks
	// (image, tool_use) are skipped.
	static std::string _PlainTextFromContent(const nlohmann::json& content);
};

#endif // HAIKU_CLAUDE_CLI_CHAT_WINDOW_H
