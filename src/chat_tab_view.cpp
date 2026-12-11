// chat_tab_view.cpp — the contents of one tab: transcript, spinner row,
// token bar and input pane.
//
// Extracted from chat_window.cpp (phase 1b of docs/TABS_PLAN.md). This step
// moves the widgets and the layout; the streaming handlers still live in
// ChatWindow and are moved in the following step, at which point the
// session's sink is retargeted from the window to this view.

#include "chat_tab_view.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>

#include <Alert.h>
#include <Clipboard.h>
#include <Bitmap.h>
#include <ControlLook.h>
#include <Entry.h>
#include <File.h>
#include <LayoutBuilder.h>
#include <MenuItem.h>
#include <Message.h>
#include <MessageFilter.h>
#include <Looper.h>
#include <NodeInfo.h>
#include <PopUpMenu.h>
#include <Path.h>
#include <Screen.h>
#include <ScrollBar.h>
#include <SplitView.h>
#include <String.h>

#include "api.h"
#include "config.h"
#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "gui_widgets.h"
#include "image_util.h"
#include "learn.h"
#include "md_text.h"
#include "models.h"
#include "paths.h"
#include "session_store.h"
#include "skills.h"
#include "syntax_highlight.h"
#include "tools.h"
#include "transcript_export.h"

using gui::ScalePx;

// Defined below with the other moved helpers; used by MessageReceived and
// AppendRemoteTurn, both of which appear earlier in the file.
static std::string PlainTextFromContent(const nlohmann::json& content);

// ── Transcript rendering helpers (moved from chat_window.cpp with the
//    streaming handlers that use them) ────────────────────────────────────
namespace {

// Thin aliases onto image_util so the drag-and-drop call sites read the same
// as they did in the window.
std::string Base64Encode(const std::string& in) { return image::Base64Encode(in); }
std::string ImageMediaType(const std::string& p) { return image::MediaTypeForPath(p); }

void AppendWithColor(BTextView* view, const std::string& text, rgb_color color,
                     float zoom = 1.0f)
{
	if (text.empty()) return;
	BFont font;
	view->GetFont(&font);
	// Render at the current zoom so appended (non-markdown) text matches
	// the user's chosen size immediately.
	if (zoom > 0.0f && zoom != 1.0f)
		font.SetSize(font.Size() * zoom);
	text_run_array* tra = static_cast<text_run_array*>(
		malloc(sizeof(text_run_array) + sizeof(text_run)));
	if (!tra) {
		view->Insert(text.c_str(), static_cast<int32>(text.size()));
		return;
	}
	tra->count          = 1;
	tra->runs[0].offset = 0;
	tra->runs[0].font   = font;
	tra->runs[0].color  = color;
	const int32 start   = view->TextLength();
	view->Insert(start, text.c_str(), static_cast<int32>(text.size()), tra);
	free(tra);
}


// CLI-style spinner vocabulary (mirrors tui.cpp): braille rotation glyphs
// and randomized gerund verbs. Kept local to the GUI so it doesn't depend
// on the terminal Spinner class.
const char* kGuiSpinnerGlyphs[] = {
	"\xE2\xA3\xBE", "\xE2\xA3\xBD", "\xE2\xA3\xBB", "\xE2\xA2\xBF",
	"\xE2\xA1\xBF", "\xE2\xA0\xBF", "\xE2\xA2\xAF", "\xE2\xA3\xB7",
};
constexpr int kGuiGlyphCount = sizeof(kGuiSpinnerGlyphs) / sizeof(kGuiSpinnerGlyphs[0]);

const char* kGuiSpinnerVerbs[] = {
	"Thinking",  "Forming",   "Pondering", "Musing",
	"Brewing",   "Weaving",   "Crafting",  "Conjuring",
	"Distilling","Scheming",  "Plotting",  "Sifting",
	"Unraveling","Cooking",   "Stewing",   "Mulling",
	"Simmering", "Reckoning", "Percolating","Chewing",
};
constexpr int kGuiVerbCount = sizeof(kGuiSpinnerVerbs) / sizeof(kGuiSpinnerVerbs[0]);

} // namespace



ChatTabView::ChatTabView(styling::CodeStyler* styler)
	:
	BView("chattab", B_WILL_DRAW | B_FRAME_EVENTS),
	fStyler(styler)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	_BuildLayout();

	// Markdown renderer (needs fOutput to exist). Scroll positioning is
	// owned by the tab — one _ScrollToBottom() per streamed chunk — so the
	// renderer's own per-line ScrollToEnd() is disabled to stop the two
	// fighting while the buffer is still reflowing.
	fMdRenderer = new md::MdRenderer(fOutput);
	fMdRenderer->SetAutoScroll(false);
}


ChatTabView::~ChatTabView()
{
	delete fMdRenderer;
	delete fSpinnerTimer;
}


void
ChatTabView::AdoptSession(std::unique_ptr<ChatSession> session)
{
	fSession = std::move(session);
	// If the tab is already on screen, start streaming into it right away;
	// otherwise AttachedToWindow does it. A BMessenger to a BHandler is only
	// valid once that handler belongs to a looper, so both paths are needed.
	if (fSession && Looper() != nullptr)
		fSession->SetTarget(BMessenger(this));

	// Seed the token bar from the session it now belongs to. This is the
	// one point every tab passes through regardless of how it was made —
	// first tab, New Tab, restore, or moved from another window — so the
	// bar's model and price are never left showing a blank until the user
	// happens to pick a model. Invalidate() on a not-yet-attached view is
	// harmless; it just draws correctly the first time it is shown.
	if (fSession)
		UpdateTokenBarPrice();
	// Same reasoning for the identity bar: this is the one point every tab
	// passes through however it was made, so the face and name are right
	// from the start rather than on the first turn.
	_RefreshIdentity();
}


// True while a turn is streaming. The window consults this before closing
// the tab or the window.
bool
ChatTabView::IsBusy() const
{
	return fSession && fSession->IsBusy();
}


bool
ChatTabView::IsDelegated() const
{
	return fSession && fSession->IsDelegated();
}


// The label shown on the tab.
//
// Deliberately NOT ChatSession::Label(): that is the Telegram registry's
// label, built from a monotonic, never-reused session id so the phone's
// "/session N" is unambiguous. As a tab label it is actively confusing —
// close five tabs and the next one you open is "GUI session 7".
//
// A tab is named after its conversation, and an empty conversation is
// simply "New chat" (browser convention). The topic arrives with the
// first turn, and _SyncChromeToSession relabels the tab then.
std::string
ChatTabView::_AssistantLabel() const
{
	if (fSession != nullptr && !fSession->Person().empty())
		return fSession->Person() + " \xE2\x96\xB8 \n";   // ▸
	return "claude \xE2\x96\xB8 \n";
}

std::string
ChatTabView::TabLabel() const
{
	if (fSession == nullptr) return std::string("New chat");

	// A person's tab is labelled by who they are, not what was last
	// discussed — the name is what tells two developers apart, and the
	// topic still shows in the tree row.
	std::string topic = fSession->Person().empty() ? fSession->Topic()
	                                               : fSession->Person();
	if (topic.empty()) return std::string("New chat");

	// Keep tabs narrow: the topic is capped at 60 characters when it is
	// captured, which is still far too wide for a tab strip.
	constexpr size_t kMaxTabLabel = 24;
	// Collapse newlines so a multi-line first prompt cannot break the strip.
	for (char& c : topic)
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	if (topic.size() > kMaxTabLabel) {
		topic.resize(kMaxTabLabel);
		// Do not cut inside a UTF-8 sequence: back off to a lead byte.
		while (!topic.empty()
		       && (static_cast<unsigned char>(topic.back()) & 0xC0) == 0x80)
			topic.pop_back();
		topic += "\xE2\x80\xA6";   // …
	}
	return topic;
}


// Stop the worker and drop the borrowed RemoteControl pointer.
//
// This MUST run from ~ChatWindow's body, not from ~ChatTabView. Child views
// are deleted by ~BWindow, which runs after ChatWindow's own members are
// destroyed — so by the time ~ChatTabView (and with it ~ChatSession) runs,
// the window's fRemote is already gone. A worker still in flight would hold
// a borrowed pointer to freed memory.
void
ChatTabView::Shutdown()
{
	if (!fSession)
		return;
	fSession->Cancel();
	fSession->Join();
	fSession->SetRemote(nullptr);
}


// Ask the window to resync chrome that depends on session state: the title,
// the tab label, the settings dialog fields and the model checkmark. Posted
// rather than called so the tab never holds a ChatWindow*.
void
ChatTabView::_NotifyWindowStateChanged()
{
	// The tab's identity can change with its state — a person named, a
	// role assigned, a session loaded — so refresh the bar from the same
	// place. SetPerson() no-ops when nothing changed.
	_RefreshIdentity();
	if (BLooper* looper = Looper())
		looper->PostMessage(gui::MSG_TAB_STATE);
}


// Ask the window to persist THIS tab's session (and refresh the session
// browser, which the window owns). The tab travels in the message: a
// colleague's delegated turn finishes in a background tab, and a save
// with no sender would write whichever tab is in front instead — the
// front tab possibly mid-turn, the colleague never saved at all.
void
ChatTabView::_RequestSessionSave()
{
	if (BLooper* looper = Looper()) {
		BMessage msg(gui::MSG_TAB_SAVE);
		msg.AddPointer("view", this);
		looper->PostMessage(&msg);
	}
}


void
ChatTabView::AttachedToWindow()
{
	BView::AttachedToWindow();

	// THE line that makes background tabs work. The session streams to this
	// view rather than to the window, so a tab that is not in front keeps
	// rendering into its own transcript and no routing logic is needed to
	// work out which tab a chunk belongs to. Re-asserted here (not only in
	// AdoptSession) because a tab moved to another window is detached and
	// re-attached, and must then stream into its new home.
	if (fSession)
		fSession->SetTarget(BMessenger(this));
}


// The streaming protocol. Every one of these arrives from this tab's own
// session sink (which targets this view, not the window), or from this tab's
// spinner runner — so a background tab keeps rendering into its own
// transcript with no routing logic anywhere. Window chrome (menus, settings,
// session browser, export panels) stays in ChatWindow and is forwarded here
// by direct method call.
void
ChatTabView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
	case gui::MSG_APPLY_SCROLL: {
		// See RestoreScroll. Scroll so the saved line is at the top;
		// the scroll bar clamps anything past the end.
		if (fPendingTopOffset >= 0 && fOutput != nullptr
		    && fPendingTopOffset < fOutput->TextLength()) {
			const BPoint at = fOutput->PointAt(fPendingTopOffset);
			fOutput->ScrollTo(BPoint(0.0f, at.y));
			if (fJumpBtn) fJumpBtn->SetEnabled(!_IsNearBottom());
		}
		fPendingTopOffset = -1;
		break;
	}

	case gui::MSG_TICK:
		_SpinnerTick();
		break;

	case gui::MSG_CHUNK: {
		const char* text = nullptr;
		if (msg->FindString("text", &text) == B_OK && text) {
			// Decide once, before inserting, whether to keep the view pinned
			// to the bottom: only if the user was already near the bottom.
			// If they had scrolled up to read, leave their position alone so
			// streaming text doesn't yank (and jitter) the view back down.
			const bool stick = _IsNearBottom();

			// First real output of the turn — erase the thinking spinner.
			_SpinnerStop();
			// If we streamed a thinking block, separate it from the reply.
			if (fInThinking) {
				_AppendText("\n");
				fInThinking = false;
			}
			if (fInWebFetch) {
				fWebFetchBuf += text;
				// If clearly not HTML after 40 chars, emit directly.
				if (fWebFetchBuf.find("text/html") == std::string::npos &&
				    fWebFetchBuf.find("<html")     == std::string::npos &&
				    fWebFetchBuf.find("<HTML")     == std::string::npos &&
				    fWebFetchBuf.size() > 40) {
					fInWebFetch = false;
					if (fMdRenderer) fMdRenderer->Write(fWebFetchBuf);
					else             _AppendText(fWebFetchBuf);
					fWebFetchBuf.clear();
				}
			} else {
				_ProcessChunk(text);
			}
			fSession->PendingAssistantText() += text;

			// Exactly one scroll per chunk (the renderer's own scrolling is
			// disabled), so the view settles in a single move instead of
			// fighting several competing ScrollToOffset() calls.
			if (stick)
				ScrollToBottom();
			else if (fJumpBtn)
				fJumpBtn->SetEnabled(true);  // new content is below the fold
		}
		break;
	}

	case gui::MSG_THINKING: {
		const char* text = nullptr;
		if (msg->FindString("text", &text) == B_OK && text) {
			const bool stick = _IsNearBottom();
			_SpinnerStop();
			// Header once per turn, then stream the reasoning dim.
			if (!fInThinking) {
				AppendWithColor(fOutput, "\xF0\x9F\x92\xAD thinking\xE2\x80\xA6\n",
				                kColorToolLine, fZoomFactor);
				fInThinking = true;
			}
			AppendWithColor(fOutput, text, kColorToolLine, fZoomFactor);
			_SettleScroll(stick);
		}
		break;
	}

	case gui::MSG_DONE:
		if (fInCodeBlock) { fInCodeBlock = false; _FlushCodeBlock(); }
		// Emit a trailing partial line before flushing so it isn't lost.
		if (!fLineBuffer.empty() && !fInCodeBlock) {
			if (fMdRenderer) fMdRenderer->Write(fLineBuffer);
			else             _AppendText(fLineBuffer);
		}
		fLineBuffer.clear();
		if (fMdRenderer)  fMdRenderer->Flush();
		fInWebFetch = false;
		fWebFetchBuf.clear();
		break;

	case gui::MSG_TOOL_START: {
		// A tool may run before any assistant text — clear the spinner.
		_SpinnerStop();
		const char* name    = nullptr;
		const char* summary = nullptr;
		msg->FindString("name",    &name);
		msg->FindString("summary", &summary);
		if (name && std::string(name) == "WebFetch") {
			fInWebFetch = true;
			fWebFetchBuf.clear();
		}
		std::string line = "\n\xE2\x9A\x99 "; // ⚙
		if (name)    { line += name;    line += ": "; }
		if (summary) { line += summary; }
		line += "\n";
		_AppendToolLine(line);
		break;
	}

	case gui::MSG_NOTICE: {
		// Workflow nudge or similar advisory. Rendered in the tool-log
		// style so it reads as system commentary, not assistant text.
		// Flush any partial streamed line first so the nudge can't tear
		// a half-rendered sentence or glue to it without a break.
		if (fMdRenderer) fMdRenderer->Flush();
		const char* text = nullptr;
		if (msg->FindString("text", &text) == B_OK && text)
			_AppendToolLine("\n" + std::string(text) + "\n");
		break;
	}

	case gui::MSG_TOOL_DONE: {
		const char* name = nullptr;
		bool        ok   = true;
		msg->FindString("name", &name);
		msg->FindBool("ok",     &ok);
		if (fInWebFetch) {
			fInWebFetch = false;
			if (!fWebFetchBuf.empty()) {
				const std::string stripped = md::StripHtml(fWebFetchBuf);
				if (fMdRenderer) fMdRenderer->Write(stripped + "\n");
				else             _AppendText(stripped + "\n");
				fWebFetchBuf.clear();
			}
		}
		std::string line = ok ? "\xE2\x9C\x85 " : "\xE2\x9D\x8C "; // ✅/❌
		if (name) line += name;
		line += '\n';
		_AppendToolLine(line);
		++fToolsUsed;
		// MSG_TOOL_START stopped the spinner. In a typed turn that is
		// right — the streamed reply is the next thing to appear. A
		// delegated turn streams nothing, so leaving it stopped makes the
		// tab read as idle between tool calls; restart it, keeping the
		// clock so the elapsed time is the turn's and not the gap's.
		if (fDelegateActive) _SpinnerStart(/*resetClock=*/false);
		break;
	}

	case gui::MSG_TOOL_DIFF: {
		_SpinnerStop();
		// Sampled before the first insert so a diff landing while the user
		// reads further up doesn't drag them back down.
		const bool diffStick = _IsNearBottom();
		// Render a structured diff (from Edit/Write tools) as coloured lines.
		// Each line in the "diff" string starts with a sigil:
		//   '!' — header / meta line (path, ellipsis notice)
		//   '+' — added line (green)
		//   '-' — removed line (red)
		//   ' ' — context line (dim grey)
		const char* rawDiff = nullptr;
		msg->FindString("diff", &rawDiff);
		if (!rawDiff || !rawDiff[0]) break;

		// Blank line before the diff block for visual separation.
		AppendWithColor(fOutput, "\n", kColorToolLine, fZoomFactor);

		std::istringstream iss(rawDiff);
		std::string line;
		while (std::getline(iss, line)) {
			if (line.empty()) {
				AppendWithColor(fOutput, "\n", kColorToolLine, fZoomFactor);
				continue;
			}
			const char sigil = line[0];
			const std::string text = line.substr(1) + "\n";
			switch (sigil) {
				case '!':
					AppendWithColor(fOutput, text, kColorDiffHeader, fZoomFactor);
					break;
				case '+':
					AppendWithColor(fOutput, "+ " + text, kColorDiffAdd, fZoomFactor);
					break;
				case '-':
					AppendWithColor(fOutput, "- " + text, kColorDiffRemove, fZoomFactor);
					break;
				default: // ' ' context
					AppendWithColor(fOutput, "  " + text, kColorToolLine, fZoomFactor);
					break;
			}
		}
		AppendWithColor(fOutput, "\n", kColorToolLine, fZoomFactor);
		_SettleScroll(diffStick);
		break;
	}

	case gui::MSG_ASK_PERM:
		_HandlePermRequest(msg);
		break;

	case gui::MSG_TRANSCRIPT_MENU:
		_ShowTranscriptMenu(msg);
		break;

	case gui::MSG_COPY_SELECTION:
		CopySelection();
		break;

	case gui::MSG_SELECT_ALL:
		SelectAllText();
		break;

	case gui::MSG_COPY_MARKDOWN:
		CopyTranscriptAsMarkdown();
		break;

	case gui::MSG_COPY_CODE: {
		int32 index = -1;
		msg->FindInt32("index", &index);
		if (index >= 0 && index < static_cast<int32>(fCodeBlocks.size()))
			_ToClipboard(fCodeBlocks[index].text);
		break;
	}

	case gui::MSG_PRESENT_PROMPT:
		// Posted by the window after it made this tab the front one, so
		// the alert opens once the chrome resync has finished rather than
		// blocking partway through it.
		_PresentPendingPrompt();
		break;

	case gui::MSG_REMOTE_APPEND:
		// A finished turn run in this session by someone else — the
		// Telegram bridge, or a colleague's Ask. Handled here rather than
		// by the window so it lands in THIS tab, not whichever is in front.
		AppendRemoteTurn(msg);
		break;

	case gui::MSG_OPEN_PERSON:
	case gui::MSG_BOARD_CHANGED:
		// Window-level requests from this session's worker (open a
		// colleague's tab; the board changed). Forward, keeping fields.
		if (Window() != nullptr) Window()->PostMessage(msg);
		break;

	case gui::MSG_ASK_CHOICE:
		_HandleChoiceRequest(msg);
		break;

	case gui::MSG_STATUS:
		// The status kinds only ever drove the window title, which the
		// window derives from the front tab's session anyway. Ask it to
		// resync rather than reaching for SetTitle from a view.
		_NotifyWindowStateChanged();
		break;

	// A colleague is working in this tab because another tab or the board
	// asked them to. DelegateSink mutes every streaming callback to avoid
	// double-rendering the finished exchange, which also means nothing
	// starts the spinner: drive it from the turn's own brackets instead.
	case gui::MSG_DELEGATE_BUSY: {
		bool busy = false;
		msg->FindBool("busy", &busy);
		fDelegateActive = busy;
		delete fSpinnerTimer;
		fSpinnerTimer = nullptr;
		if (busy) {
			fTurnStartTime = system_time();
			fToolsUsed     = 0;
			_SpinnerStart();
			BMessage tickMsg(gui::MSG_TICK);
			fSpinnerTimer =
				new BMessageRunner(BMessenger(this), &tickMsg, 80000LL);
		} else {
			_SpinnerStop();
		}
		break;
	}

	case gui::MSG_ERR: {
		_SpinnerStop();
		const char* text = nullptr;
		if (msg->FindString("text", &text) == B_OK && text) {
			AppendWithColor(fOutput,
			    std::string("\n\xE2\x9A\xA0 ") + text + "\n", // ⚠
			    kColorError, fZoomFactor);
			// Deliberately unconditional: an error outranks the user's
			// reading position — it should never scroll past unseen.
			ScrollToBottom();
		}
		break;
	}

	case gui::MSG_TOKENS: {
		int32 input  = 0;
		int32 output = 0;
		bool  ok     = true;
		msg->FindInt32("input",  &input);
		msg->FindInt32("output", &output);
		// "max" rides along in this message but is the max OUTPUT tokens,
		// not a context window — see the gauge below for why that
		// mattered. It is deliberately not read here.
		msg->FindBool("ok",      &ok);
		int32 context = 0;
		bool  tooLong = false;
		msg->FindInt32("context", &context);
		msg->FindBool("too_long", &tooLong);
		// Remember whether the turn completed cleanly so MSG_WORKER_DONE
		// only commits the mutated history on success.
		fSession->SetTurnCommitted(ok);
		fSession->SetTurnContext(context, tooLong);
		fSession->AddTokens(input, output);
		if (fTokenBar) {
			// The gauge is "how full is the context": the last model call's
			// input including cached tokens (context). `input` is summed
			// over the turn's tool rounds and excludes the cache, so it is
			// only a fallback for a turn that reported no usage at all.
			fTokenBar->SetTokens(context > 0 ? context
			                     : input > 0 ? input : fSession->InputTokens(),
			                     fContextWindow);
			fTokenBar->SetStats(fSession->TurnCount(), fSession->InputTokens(), fSession->OutputTokens());
		}
		break;
	}

	case gui::MSG_WORKER_DONE: {
		// Join the worker so the sink is only freed after the thread has
		// fully exited (no use-after-free).
		fSession->Join();

		// Stop spinner.
		delete fSpinnerTimer;
		fSpinnerTimer = nullptr;
		_SpinnerStop();

		// Flush any open code block.
		if (fInCodeBlock) { fInCodeBlock = false; _FlushCodeBlock(); }
		// Emit a final partial line (a response that didn't end in '\n')
		// before flushing the renderer so trailing text isn't dropped.
		if (!fLineBuffer.empty() && !fInCodeBlock) {
			if (fMdRenderer) fMdRenderer->Write(fLineBuffer);
			else             _AppendText(fLineBuffer);
		}
		fLineBuffer.clear();
		if (fMdRenderer)  fMdRenderer->Flush();
		fInWebFetch = false;
		fWebFetchBuf.clear();

		// Commit the turn to history. ChatSession owns the rules (adopt the
		// worker's array on success, rebuild from the pending text on
		// cancellation, replace context on /compact) and reports what it
		// did so we can render the right notice.
		const bool turnOk = fSession->TurnCommitted();
		switch (fSession->CommitTurn()) {
			case ChatSession::TurnOutcome::kCompacted:
				_AppendToolLine("\xE2\x9C\x93 context compacted \xE2\x80\x94 "
					"conversation summarized; on-screen history kept\n");
				if (fSession->HasRetry())
					BMessenger(this).SendMessage(gui::MSG_RETRY_TURN);
				break;
			case ChatSession::TurnOutcome::kCompactFailed:
				_AppendToolLine("[compact failed \xE2\x80\x94 history unchanged]\n");
				if (fSession->HasRetry()) {
					fSession->DropRetry();
					_AppendToolLine("[your last message was not sent \xE2\x80\x94 "
						"the conversation is still too long]\n");
				}
				break;
			case ChatSession::TurnOutcome::kTooLong:
				// The request never reached the model. Compact and resend
				// it, instead of leaving the user to work out that only a
				// compaction (which used to fail too) gets them going.
				if (fAutoCompacts < 2) {
					BMessage again(gui::MSG_AUTO_COMPACT);
					again.AddString("reason", "the conversation no longer "
						"fits the model's context window; your message "
						"will be resent afterwards");
					BMessenger(this).SendMessage(&again);
				} else {
					fSession->DropRetry();
					_AppendToolLine("[still too long after compacting \xE2\x80\x94 "
						"message not sent; start a new conversation]\n");
				}
				break;
			case ChatSession::TurnOutcome::kNormal: {
				// Compact ahead of the limit, like the CLI does: the
				// threshold is config "compact.auto_threshold" (0.8; 0
				// turns it off).
				const double threshold = config::Load().compact_auto_threshold;
				const int    used      = fSession->ContextTokens();
				if (turnOk && threshold > 0.0 && fContextWindow > 0
						&& fAutoCompacts < 2
						&& used >= threshold * fContextWindow) {
					const int pct = static_cast<int>(
						100.0 * used / fContextWindow + 0.5);
					BMessage again(gui::MSG_AUTO_COMPACT);
					again.AddString("reason", ("context " + std::to_string(pct)
						+ "% full").c_str());
					BMessenger(this).SendMessage(&again);
				}
				break;
			}
		}

		if (fTokenBar)
			fTokenBar->SetStats(fSession->TurnCount(), fSession->InputTokens(), fSession->OutputTokens());
		_SetBusy(false);
		_NotifyWindowStateChanged();

		// Streamed text is now inserted pre-scaled to the current zoom
		// (the renderer and AppendWithColor honour fZoomFactor), so no
		// retro-scaling is needed here.

		// Auto-save session to BFS after every completed turn.
		_RequestSessionSave();

		// Hand the window-scoped tail of the turn back to the window: the
		// skill menu, the session browser and the desktop notification are
		// window chrome, and with several tabs the notification must describe
		// the tab that actually finished — so the facts travel in the message
		// rather than being re-derived from whichever session is in front.
		{
			const int elapsedSec =
				static_cast<int>((system_time() - fTurnStartTime) / 1000000LL);

			// First non-empty line of the reply, for the notification body.
			// Content may be a plain string or an array of typed blocks
			// (any turn that used a tool), so it must go through
			// PlainTextFromContent — calling .value("content", "") on an
			// array throws type_error.302 and aborts the app.
			std::string preview;
			for (auto it = fSession->Messages().rbegin();
			     it != fSession->Messages().rend(); ++it) {
				if (it->is_object() && it->value("role", "") == "assistant") {
					preview = PlainTextFromContent(
						it->contains("content") ? (*it)["content"]
						                        : nlohmann::json{});
					break;
				}
			}
			const size_t first = preview.find_first_not_of(" \t\n\r");
			preview = (first == std::string::npos) ? std::string()
			                                       : preview.substr(first);
			if (preview.size() > 120) {
				preview.resize(117);
				preview += "\xE2\x80\xA6"; // …
			}

			BMessage done(gui::MSG_TAB_TURN_DONE);
			done.AddInt32("tools",   fToolsUsed);
			done.AddInt32("seconds", elapsedSec);
			done.AddBool("learn",    fSession->LearnPending());
			done.AddBool("notify",   fSession->NotificationsEnabled());
			done.AddInt32("minsec",  fSession->NotifyMinSeconds());
			done.AddString("preview", preview.c_str());
			fSession->SetLearnPending(false);
			if (BLooper* looper = Looper())
				looper->PostMessage(&done);
		}
		break;
	}

	case gui::MSG_AUTO_COMPACT: {
		// The finished turn has fully restored idle by now. Something may
		// have started meanwhile (the user typed fast); then skip — the
		// next turn's end checks again, and a too-long one retries.
		if (fSession->IsBusy()) break;
		const char* reason = nullptr;
		msg->FindString("reason", &reason);
		++fAutoCompacts;
		LaunchCompact(reason != nullptr ? reason : "context full");
		break;
	}

	case gui::MSG_RETRY_TURN:
		if (!fSession->IsBusy()) _StartRetry();
		break;

	default:
		BView::MessageReceived(msg);
	}
}


void
ChatTabView::FrameResized(float w, float h)
{
	BView::FrameResized(w, h);
}


void
ChatTabView::_BuildLayout()
{
	// ── Output BTextView (always-dark chat area) ─────────────────────────────
	// B_FOLLOW_ALL so the text view fills its enclosing BScrollView (the chat
	// uses all available space). The scroll view — not this view — is what
	// the window layout sizes; we give fScroll explicit min AND max sizes
	// below so the layout is free to shrink/grow it without the BTextView's
	// content-derived minimum freezing the whole window's width.
	fOutput = new ChatTextView(BRect(0, 0, 600, 400), "output",
	                        BRect(4, 4, 596, 396),
	                        B_FOLLOW_ALL, B_WILL_DRAW | B_FRAME_EVENTS);
	fOutput->MakeEditable(false);
	fOutput->MakeSelectable(true);
	fOutput->SetWordWrap(true);
	fOutput->SetStylable(true);
	fOutput->SetViewColor(kColorChatBg);
	fOutput->SetLowColor(kColorChatBg);
	fOutput->SetHighColor(kColorText);
	fOutput->SetFontAndColor(be_fixed_font, B_FONT_ALL, &kColorText);
	// Pin a small explicit minimum directly on the text view. A bare
	// BTextView reports a content-derived minimum (often its current
	// width), which propagates up through the BScrollView and the
	// BSplitView and freezes the whole window's minimum width at the
	// current content width. An explicit small min keeps the window
	// freely shrinkable; B_FOLLOW_ALL still lets it fill the scroll view.
	fOutput->SetExplicitMinSize(BSize(80, 40));

	// B_NO_BORDER: a bordered scroll view draws a light grey bevel whose
	// bottom edge reads as a divider between the chat and the spinner row
	// below it. Without it the chat surface and the spinner row share one
	// continuous background (both kColorChatBg) and read as a single pane.
	fScroll = new BScrollView("scroll", fOutput,
	                          B_FOLLOW_NONE, 0, false, true, B_NO_BORDER);
	// Decouple the chat's layout size from the BTextView's content-derived
	// size: an explicit min lets it yield space to the fixed bottom strip,
	// and an explicit *max* of unlimited tells the layout it may grow to
	// fill all available space (so the chat uses the whole window) without
	// the inner BTextView's intrinsic minimum freezing the window width.
	fScroll->SetExplicitMinSize(BSize(120, 50));
	fScroll->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNLIMITED));
	// Also pin the *preferred* width small. The BScrollView otherwise
	// derives a preferred width from its target's current content width and
	// the window's BGroupLayout latches that as a minimum, re-freezing the
	// window (and clipping the bottom buttons) once the frame shrinks past
	// the current content width.
	fScroll->SetExplicitPreferredSize(BSize(120, 50));

	// ── Welcome splash (shown above the chat until the first turn) ───────────
	fWelcome = new WelcomeView();

	// Jump-to-newest button. It lives in the bottom button column beside
	// Send/Clear rather than floating over the chat: as a window-level
	// overlay it was positioned from fScroll->Frame(), which is in the
	// chat column's coordinate space, so it landed near the top-left of
	// the window instead of over the chat. Keeping it in the layout also
	// means it can never drift out of place on resize.
	//
	// It lives at the right end of the spinner strip below the chat (see
	// the strip's construction further down), so it sits with the chat it
	// acts on rather than among the input controls. Permanently visible
	// and enabled only when there is content below the viewport — on a
	// fixed-height row a disabled button costs nothing and keeps the row
	// from ever changing shape.
	fJumpBtn = new BButton("jumpbtn", "\xE2\x86\x93", // ↓
	                        new BMessage(gui::MSG_JUMP_BOTTOM));
	fJumpBtn->SetToolTip("Scroll down to the newest message");
	fJumpBtn->SetEnabled(false);

	// ── Token bar ────────────────────────────────────────────────────────────
	fTokenBar = new TokenBar();
	// Mirror any pre-existing ludicrous state (e.g. restored session) so the
	// badge matches the Tools menu checkmark from the start.
	fTokenBar->SetLudicrous(api::g_ludicrous_mode.load());

	// ── Session list ─────────────────────────────────────────────────────────
	// The saved-session browser lives in its own floating SessionWindow now
	// (View ▸ Sessions toggles it), not a docked sidebar. It is created lazily
	// the first time the user opens it (_ToggleSessionList) so the chat window
	// stays lean; fSessionList points at the list inside that window once it
	// exists.

	// ── Input area ───────────────────────────────────────────────────────────
	fInput = new InputView("input");
	// Wrap the input in a BScrollView so a vertical scrollbar appears on the
	// right when the typed text grows taller than the visible area. Horizontal
	// scrolling stays off (the input word-wraps).
	fInputScroll = new BScrollView("inputscroll", fInput,
		B_FOLLOW_ALL, B_FRAME_EVENTS, false /*horizontal*/, true /*vertical*/,
		B_NO_BORDER);
	// A BTextView only grows to its content height, so when the typed text is
	// shorter than the input area the scroll view shows its own background
	// below the text — a grey strip against the dark input. Paint the scroll
	// view (and its inner document area) in the same dark chat colour so that
	// empty region blends seamlessly with the input instead of showing grey.
	fInputScroll->SetViewColor(kColorChatBg);
	fInputScroll->SetLowColor(kColorChatBg);
	// Host the scroll view in an InputContainer (Genio TerminalTab pattern):
	// the container claims the layout space and manually resizes the scroll
	// view to fill it, so the input reliably takes the whole bottom-bar area
	// without any content-driven size overrides. The starting height is a
	// few text lines tall.
	font_height ifh;
	be_plain_font->GetHeight(&ifh);
	const float kInputLineH = ifh.ascent + ifh.descent + ifh.leading + 1.0f;
	const float kInputRowH  = 5.0f * kInputLineH + 12.0f;
	fInputHost = new InputContainer("inputhost");
	fInputHost->SetContent(fInputScroll, kInputRowH);

	// NOTE: the model picker and the settings dialog are window chrome and
	// stay in ChatWindow::_BuildLayout — they are per-window today and
	// become per-front-tab in phase 4.

	// ── Find bar (hidden until Cmd-F) ─────────────────────────────────────────
	// A thin horizontal strip: query field | ◀ | ▶ | counter | ✕.
	fFindField = new BTextControl("findfield", nullptr, "",
	                              new BMessage(gui::MSG_FIND_NEXT));
	fFindField->SetModificationMessage(new BMessage(gui::MSG_FIND_LIVE));
	// Esc inside the find field closes the find bar. The filter must go on the
	// inner BTextView (the view that is actually focused and receives key
	// events) — a filter on the BTextControl itself never sees the keystroke.
	if (BTextView* findTV = fFindField->TextView()) {
		findTV->AddFilter(new BMessageFilter(B_KEY_DOWN,
			[](BMessage* msg, BHandler** /*target*/, BMessageFilter* filter)
				-> filter_result {
				const char* bytes = nullptr;
				if (msg->FindString("bytes", &bytes) == B_OK
				    && bytes != nullptr && bytes[0] == B_ESCAPE) {
					if (BLooper* looper = filter->Looper())
						looper->PostMessage(gui::MSG_FIND_CLOSE);
					return B_SKIP_MESSAGE;
				}
				return B_DISPATCH_MESSAGE;
			}));
	}
	fFindStatus = new BStringView("findstatus", "");
	BButton* findPrev  = new BButton("findprev",  "\xE2\x97\x80", // ◀
	                                  new BMessage(gui::MSG_FIND_PREV));
	BButton* findNext  = new BButton("findnext",  "\xE2\x96\xB6", // ▶
	                                  new BMessage(gui::MSG_FIND_NEXT));
	BButton* findClose = new BButton("findclose", "\xE2\x9C\x95", // ✕
	                                  new BMessage(gui::MSG_FIND_CLOSE));
	findPrev->SetExplicitSize(BSize(ScalePx(32), B_SIZE_UNSET));
	findNext->SetExplicitSize(BSize(ScalePx(32), B_SIZE_UNSET));
	findClose->SetExplicitSize(BSize(ScalePx(32), B_SIZE_UNSET));

	fFindBar = new BView("findbar", B_WILL_DRAW | B_SUPPORTS_LAYOUT);
	fFindBar->SetResizingMode(B_FOLLOW_NONE);
	fFindBar->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	BLayoutBuilder::Group<>(fFindBar, B_HORIZONTAL, B_USE_SMALL_SPACING)
		.SetInsets(B_USE_SMALL_INSETS, 4, B_USE_SMALL_INSETS, 4)
		.Add(new BStringView("findlabel", "Find:"), 0.0f)
		.Add(fFindField, 1.0f)
		.Add(findPrev, 0.0f)
		.Add(findNext, 0.0f)
		.Add(fFindStatus, 0.0f)
		.Add(findClose, 0.0f)
	.End();

	// ── Layout ────────────────────────────────────────────────────────────────
	// The chat area is now the sole horizontal content — the saved-session
	// browser lives in its own floating SessionWindow, so there is no docked
	// sidebar or horizontal splitter here. The chat column (welcome splash +
	// scroll) is a BGroupView so its own layout reflows its children on
	// resize.
	BGroupView* chatColumn = new BGroupView("chatcolumn", B_VERTICAL, 0.0f);
	BLayoutBuilder::Group<>(chatColumn)
		.Add(fWelcome, 0.0f)
		.Add(fScroll, 1.0f)
	.End();

	// ── Bottom input pane ─────────────────────────────────────────────────────
	// Built to match Genio's ConsoleIOTabView verbatim — the golden-standard
	// pane with a content area and a side button column:
	//
	//   Group(this, B_HORIZONTAL, 0.0f)
	//     .Add(content, 3.0f)
	//     .AddGroup(B_VERTICAL, 0.0f)
	//       .SetInsets(B_USE_SMALL_SPACING)
	//       .AddGlue()
	//       .Add(button)…
	//     .End()
	//
	// The input takes weight 3 (fills all leftover width); the buttons live
	// in a weight-0 vertical sub-group with a leading glue, so they keep
	// their natural width pinned to the right and never get clipped or
	// stretched. fInputBar is a BGroupView so its own layout reflows its
	// children on a live resize (no LayoutView/InvalidateTree hack needed).
	// ── Bottom input pane ─────────────────────────────────────────────────────
	// Genio ConsoleIOTabView idiom: input fills the width (weight 1), a
	// compact button column sits on the right. The input scroll view is told
	// to FILL the row height (B_SIZE_UNLIMITED max) so it is exactly as tall
	// as the button column — no top/bottom misalignment or dead gap. The row
	// height is therefore driven by the buttons (two visible at a time, since
	// Send and Stop share a slot), giving a comfortable multi-line input.
	fSend = new BButton("send", "Send", new BMessage(gui::MSG_SEND));
	fSend->MakeDefault(true);
	fStop = new BButton("stop", "Stop", new BMessage(gui::MSG_CANCEL));
	fStop->Hide();   // hidden until busy; Send shows in its place
	fClearBtn = new BButton("clearbtn", "Clear",
		new BMessage(gui::MSG_CLEAR_OUTPUT));
	// A uniform button width keeps the column tidy.
	float inBtnW = std::max({ fSend->PreferredSize().Width(),
	                          fStop->PreferredSize().Width(),
	                          fClearBtn->PreferredSize().Width() });
	fSend->SetExplicitSize(BSize(inBtnW, B_SIZE_UNSET));
	fStop->SetExplicitSize(BSize(inBtnW, B_SIZE_UNSET));
	fClearBtn->SetExplicitSize(BSize(inBtnW, B_SIZE_UNSET));

	fInputBar = new BGroupView("inputbar", B_HORIZONTAL, B_USE_SMALL_SPACING);
	fInputBar->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	BLayoutBuilder::Group<>(fInputBar)
		.SetInsets(0.0f, 0.0f, 0.0f, 0.0f)
		.Add(fInputHost, 1.0f)
		.AddGroup(B_VERTICAL, B_USE_SMALL_SPACING, 0.0f)
			.SetInsets(0.0f, 0.0f, 2.0f, 2.0f)
			// Trailing glue pushes the button column to the TOP of the input
			// pane, so Send/Stop/Clear sit at the top edge of the input area.
			.Add(fSend)
			.Add(fStop)
			.Add(fClearBtn)
			.AddGlue()
		.End()
	.End();

	// ── Bottom pane container ──────────────────────────────────────────────────
	// The find bar and input bar form one logical "input pane" that docks
	// against the chat area. Grouping them into a single BGroupView lets the
	// whole pane be the bottom item of a vertical BSplitView, so the divider
	// between chat and input is draggable (Genio editor/output split idiom).
	// The token bar is NOT part of this pane: it belongs to the chat area
	// above the divider, so the divider sits directly below the token bar and
	// the usage readout stays pinned to the chat output it describes.
	BGroupView* inputPane = new BGroupView("inputpane", B_VERTICAL, 0.0f);
	fInputPane = inputPane;   // keep a member handle for show/hide toggling
	inputPane->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	BLayoutBuilder::Group<>(inputPane)
		.Add(fFindBar, 0.0f)
		.Add(fInputBar, 1.0f)
	.End();
	// Do NOT force an explicit minimum on the pane. Genio's ConsoleIOTabView
	// lets the layout engine derive the pane's minimum from its children, so
	// the button column (Send/Stop/Clear) always reserves its full height and
	// the buttons never clip when the window or splitter shrinks the pane.
	// The input host carries its own small min; the derived pane min is the
	// taller of the input row and the button column.

	// ── Chat area (top of the vertical split) ──────────────────────────────────
	// The sidebar/chat split plus the token bar form the top item. Keeping the
	// token bar here — above the divider — means the draggable divider sits
	// directly below the token bar, and the usage readout stays attached to the
	// chat output it summarises rather than riding up and down with the input.
	// ── Spinner strip ────────────────────────────────────────────────────────
	// A thin row directly below the chat holding the "thinking…" indicator
	// on the left and the jump-to-latest button on the right. Its height is
	// reserved permanently.
	//
	// The spinner used to be written into the chat BTextView and rewritten
	// every 80 ms, which changed the document length on every tick —
	// reflowing the text and fighting the scroll position. That was the
	// jitter during a reply. A dedicated row never changes the layout, so
	// ticking it costs one SetText().
	fSpinnerView = new BStringView("spinnertext", "");
	fSpinnerView->SetViewColor(kColorChatBg);
	fSpinnerView->SetLowColor(kColorChatBg);
	fSpinnerView->SetHighColor(kColorInputCyan);

	BGroupView* spinnerRow = new BGroupView("spinnerrow", B_HORIZONTAL,
	                                        B_USE_SMALL_SPACING);
	spinnerRow->SetViewColor(kColorChatBg);
	{
		font_height sfh;
		be_plain_font->GetHeight(&sfh);
		const float textH = std::ceil(sfh.ascent + sfh.descent + sfh.leading);
		// Tall enough for a compact square button, so the row height is
		// stable whether or not the button is showing.
		const float rowH  = std::max(textH + ScalePx(4.0f), ScalePx(22.0f));
		// Match the chat's vertical scrollbar so the button lines up with
		// the scrollbar column above it. GetScrollBarWidth() returns the
		// BRect-style width (right - left), which spans one more pixel
		// column than its value — measured 31.0 for a 32-pixel bar — so
		// add one to get the pixel width the layout wants.
		//
		// B_V_SCROLL_BAR_WIDTH is only a last-resort fallback: it is a
		// static 14.0 and is badly wrong wherever the user has resized
		// their scrollbars (31.0 on this system).
		float sbW = B_V_SCROLL_BAR_WIDTH;
		if (be_control_look != nullptr) {
			const float w = be_control_look->GetScrollBarWidth(B_VERTICAL);
			if (w > 0.0f) sbW = w;
		}
		fJumpBtn->SetExplicitSize(BSize(sbW + 1.0f, rowH));
		spinnerRow->SetExplicitSize(BSize(B_SIZE_UNSET, rowH));
		spinnerRow->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, rowH));
	}
	BLayoutBuilder::Group<>(spinnerRow)
		// No right inset: any padding there shows as a black gap between
		// the button and the window edge. Left inset only, to keep the
		// spinner text off the edge.
		.SetInsets(B_USE_SMALL_INSETS, 0.0f, 0.0f, 0.0f)
		// Glue rather than a weight on the label: a BStringView will not
		// stretch past its preferred width, so a weight would leave the
		// button parked right after the text instead of at the edge. The
		// glue absorbs all spare width and pins the button hard right.
		.Add(fSpinnerView, 0.0f)
		.AddGlue()
		.Add(fJumpBtn,     0.0f)
	.End();

	// Outer bar: panel grey. The spinner row is a sibling of the chat
	// column, so it runs the full width and its surface aligns with the
	// chat's left edge (no sidebar splitter to inset around any more).
	BGroupView* spinnerBar = new BGroupView("spinnerbar", B_HORIZONTAL, 0.0f);
	spinnerBar->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	BLayoutBuilder::Group<>(spinnerBar)
		.SetInsets(0.0f, 0.0f, 0.0f, 0.0f)
		.Add(spinnerRow, 1.0f)
	.End();

	BGroupView* chatArea = new BGroupView("chatarea", B_VERTICAL, 0.0f);
	chatArea->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	BLayoutBuilder::Group<>(chatArea)
		.Add(chatColumn, 1.0f)
		.Add(spinnerBar, 0.0f)
		.Add(fTokenBar,  0.0f)
	.End();

	// ── Vertical split: chat (top) over input pane (bottom) ────────────────────
	// Mirrors Genio's nested AddSplit(B_VERTICAL): the chat area (sidebar/chat
	// split + token bar) is the top item, the input pane the bottom item, so
	// dragging the divider trades height between the chat output and the input.
	fVSplit = new BSplitView(B_VERTICAL, 1.0f);
	fVSplit->SetName("vsplit");
	BLayoutBuilder::Split<>(fVSplit)
		.Add(chatArea,  0.89f)   // chat area — takes most of the height
		.Add(inputPane, 0.11f);  // input pane — collapsible (~half its old size)
	// The input pane is collapsible; the chat (index 0) is not.
	fVSplit->SetCollapsible(0, false);
	fVSplit->SetCollapsible(1, true);
	// Belt-and-suspenders: pin the pane's minimum height to the input bar's
	// own derived minimum (the button column / input row), NOT the whole
	// pane's (which includes the currently-hidden find bar). This gives the
	// vertical BSplitView an unambiguous floor so it can never crush the pane
	// and clip the Send/Stop/Clear buttons, without wasting input height on
	// the find bar while it is hidden.
	inputPane->SetExplicitMinSize(BSize(B_SIZE_UNSET,
	                                     fInputBar->MinSize().height));

	// Find bar starts hidden; Cmd-F reveals it.
	if (fFindBar) fFindBar->Hide();

	// Derived floors, computed here while chatArea / fInputBar are in scope.
	fMinContentH = std::max(ScalePx(120.0f), chatArea->MinSize().height)
	             + fVSplit->SplitterSize()
	             + fInputBar->MinSize().height;
	fMinContentW = std::max({ ScalePx(360.0f),
	                          fInputBar->MinSize().width + ScalePx(8.0f),
	                          chatArea->MinSize().width  + ScalePx(8.0f) });

	// The split is this view's only child.
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fVSplit, 1.0f)
	.End();
}


void ChatTabView::_AppendText(const std::string& text)
{
	// Capture the position BEFORE inserting: appending changes the scroll
	// range, so asking afterwards would always look like "at the bottom".
	// Only follow the output if the user was already there — otherwise
	// leave their scroll position alone so they can read undisturbed.
	const bool stick = _IsNearBottom();
	AppendWithColor(fOutput, text, kColorText, fZoomFactor);
	_SettleScroll(stick);
}


void ChatTabView::_AppendToolLine(const std::string& text)
{
	const bool stick = _IsNearBottom();
	AppendWithColor(fOutput, text, kColorToolLine, fZoomFactor);
	_SettleScroll(stick);
}


// What to do with the scroll position after appending. Either follow the
// output, or light the jump button — the button is the ONLY indication
// that something landed below the fold, so every append path has to end
// here. It used to be handled inline in the streaming-text case alone,
// which meant a conversation whose content arrives any other way — a
// delegated turn, a Telegram turn, tool lines, a restored transcript —
// grew silently with the button greyed out.
void ChatTabView::_SettleScroll(bool wasNearBottom)
{
	if (wasNearBottom)
		ScrollToBottom();
	else if (fJumpBtn != nullptr)
		fJumpBtn->SetEnabled(true);
}


static std::string SpinnerLineText(int step, int verb, bigtime_t start)
{
	const char* glyph = kGuiSpinnerGlyphs[step % kGuiGlyphCount];
	const char* v     = kGuiSpinnerVerbs[verb % kGuiVerbCount];
	const int total = static_cast<int>((system_time() - start) / 1000000LL);
	char elapsed[24];
	if (total < 60)
		std::snprintf(elapsed, sizeof(elapsed), "%ds", total);
	else
		std::snprintf(elapsed, sizeof(elapsed), "%dm %ds", total / 60, total % 60);
	return std::string(glyph) + " " + v + "\xE2\x80\xA6  " + elapsed;
}


void ChatTabView::_SpinnerStart(bool resetClock)
{
	fSpinnerStep   = 0;
	fSpinnerVerb   = static_cast<int>((system_time() / 1000) % kGuiVerbCount);
	// Resuming mid-turn keeps the original start time, so the elapsed
	// counter measures the whole turn rather than the gap since the last
	// tool call.
	if (resetClock) fSpinnerStart = system_time();
	fSpinnerActive = true;
	if (fSpinnerView)
		fSpinnerView->SetText(SpinnerLineText(fSpinnerStep, fSpinnerVerb,
		                                      fSpinnerStart).c_str());
}


void ChatTabView::_SpinnerTick()
{
	if (!fSpinnerActive) return;
	fSpinnerStep++;
	if (fSpinnerView)
		fSpinnerView->SetText(SpinnerLineText(fSpinnerStep, fSpinnerVerb,
		                                      fSpinnerStart).c_str());
}


void ChatTabView::_SpinnerStop()
{
	if (!fSpinnerActive) return;
	fSpinnerActive = false;
	// Clear the text but keep the strip's reserved height.
	if (fSpinnerView) fSpinnerView->SetText("");
}


void ChatTabView::ScrollToBottom()
{
	fOutput->ScrollToOffset(fOutput->TextLength());
	// Nothing is below the fold any more.
	if (fJumpBtn) fJumpBtn->SetEnabled(false);
}


void ChatTabView::_DismissWelcome()
{
	// Only the icon-and-slogan splash collapses. When the tab belongs to a
	// person the bar is permanent chrome — it is how you tell whose
	// conversation this is, which matters most once the transcript is long
	// enough that the labels have scrolled away.
	if (fWelcome == nullptr || fWelcome->IsHidden()) return;
	if (fSession != nullptr && !fSession->Person().empty()) return;
	fWelcome->Hide();
}


void ChatTabView::ReloadAvatar()
{
	// Re-sync the identity first. WelcomeView caches the session path it
	// was last given, and _RefreshIdentity() only runs when a tab adopts a
	// session or its state changes — neither of which happens when a person
	// is created (_NewSessionInRole names the session and only then saves
	// it, which is when it first gets a path). So the bar can still be
	// holding the empty name and path it was built with, and _LoadFace()
	// gives up on those, leaving the picked face invisible until the next
	// turn or a relaunch.
	_RefreshIdentity();
	if (fWelcome != nullptr) fWelcome->ReloadFace();
}


// Re-read the tab's identity from its session. Public because the window
// resyncs chrome (_SyncChromeToSession) at points the tab cannot observe —
// a person being created or renamed, a role assigned, a session saved for
// the first time.
void ChatTabView::RefreshIdentity()
{
	_RefreshIdentity();
}


// Push the tab's identity into the bar: the person's face, their name and
// their role. Cheap to call on any chrome resync — SetPerson() returns at
// once when nothing has changed.
void ChatTabView::_RefreshIdentity()
{
	if (fWelcome == nullptr || fSession == nullptr) return;

	const std::string person = fSession->Person();
	std::string roleLabel;
	std::string color;
	if (!fSession->Role().empty()) {
		roleLabel = fSession->Role();
		// Prefer the role's job title and colour, the same two fields the
		// tree and the board draw a person with.
		if (agents::RegistryPtr registry = fSession->Agents()) {
			if (const agents::Agent* agent = registry->Find(fSession->Role())) {
				if (!agent->title.empty()) roleLabel = agent->title;
				color = agent->color;
			}
		}
	}

	fWelcome->SetPerson(person, roleLabel, color, fSession->SessionPath());
	if (!person.empty() && fWelcome->IsHidden())
		fWelcome->Show();
}


bool ChatTabView::_IsNearBottom() const
{
	const BScrollBar* sb = fScroll->ScrollBar(B_VERTICAL);
	if (!sb) return true;
	float sbMin = 0.0f, sbMax = 0.0f;
	sb->GetRange(&sbMin, &sbMax);
	return (sbMax - sb->Value()) < 24.0f;
}


static bool IsFence(const std::string& line, std::string& lang)
{
	if (line.size() < 3) return false;
	if (line[0] != '`' || line[1] != '`' || line[2] != '`') return false;
	lang.clear();
	for (size_t i = 3; i < line.size(); ++i) {
		const char c = line[i];
		if (c == '\n' || c == '\r' || c == ' ') break;
		lang += c;
	}
	return true;
}


void ChatTabView::_ProcessChunk(const std::string& chunk)
{
	for (char c : chunk) {
		fLineBuffer += c;
		if (c != '\n') continue;

		const std::string line = fLineBuffer;
		fLineBuffer.clear();

		std::string lang;
		if (!fInCodeBlock) {
			if (IsFence(line, lang)) {
				if (fMdRenderer) fMdRenderer->Flush();
				fInCodeBlock = true;
				fCodeLang    = lang;
				fCodeBuffer.clear();
			} else {
				if (fMdRenderer) fMdRenderer->Write(line);
				else             _AppendText(line);
			}
		} else {
			if (IsFence(line, lang) && lang.empty()) {
				fInCodeBlock = false;
				_FlushCodeBlock();
			} else {
				fCodeBuffer += line;
			}
		}
	}

	// A trailing partial line (no terminating '\n' yet) is intentionally
	// left in fLineBuffer: the next chunk appends to it and the fence /
	// markdown logic above runs once the line actually completes. The
	// renderer also buffers internally, so passing partial text here would
	// either render nothing (held until newline) or risk processing an
	// incomplete fence marker. The end-of-turn handler flushes any final
	// partial line via the explicit fLineBuffer write + fMdRenderer->Flush().
}


// Map a syntax::TokenKind to an rgb_color and bold flag for BTextView.
// Colours are chosen to read well on the dark code-block background.
static void TokenStyle(syntax::TokenKind kind,
                       rgb_color& color, bool& bold)
{
	bold = false;
	switch (kind) {
		case syntax::TokenKind::Keyword:
			color = {220, 100, 220, 255}; bold = true;  break; // bold magenta
		case syntax::TokenKind::Type:
			color = { 80, 200, 220, 255}; bold = true;  break; // bold cyan
		case syntax::TokenKind::Preprocessor:
			color = {200, 100, 200, 255};                break; // magenta
		case syntax::TokenKind::String:
			color = {100, 200, 100, 255};                break; // green
		case syntax::TokenKind::Number:
			color = { 80, 200, 200, 255};                break; // cyan
		case syntax::TokenKind::Comment:
			color = {130, 130, 140, 255};                break; // dim grey
		case syntax::TokenKind::Operator:
			color = {210, 180,  80, 255};                break; // yellow
		case syntax::TokenKind::Constant:
			color = {220, 180,  60, 255}; bold = true;  break; // bold yellow
		case syntax::TokenKind::Builtin:
			color = { 80, 200,  80, 255}; bold = true;  break; // bold green
		case syntax::TokenKind::Variable:
			color = { 80, 200, 200, 255};                break; // cyan
		case syntax::TokenKind::Special:
			color = {220,  80,  80, 255}; bold = true;  break; // bold red
		default: // Plain
			color = {200, 200, 160, 255};                break; // warm cream
	}
}


void ChatTabView::_FlushCodeBlock()
{
	if (fCodeBuffer.empty()) return;

	// Sampled before any insert, for the same reason as _AppendText().
	const bool stick = _IsNearBottom();

	// Render the code block as styled text in the BTextView.
	// Embedding BScintillaView as a child of BTextView is unreliable —
	// Scintilla's internal state isn't ready until the view is fully
	// attached to the screen, causing GPF crashes on SendMessage().
	// Styled BTextView runs are simpler and crash-free.

	// Where this block starts in the transcript, so a right-click inside
	// it can find it again. Recorded before the language label so the
	// label counts as part of the block for hit-testing — it reads as part
	// of it on screen — while the clipboard still gets only the source.
	// fOutput is an invariant of a constructed tab (built in _BuildLayout,
	// dereferenced unguarded throughout this file), so it is read plainly
	// here. A defensive null check would not protect anything and would
	// tell the static analyser the pointer is nullable — which made it
	// flag two pieces of correct code elsewhere in the file.
	const int32 blockStart = fOutput->TextLength();

	if (fMdRenderer) {
		// ── Language label (italic, dim) ─────────────────────────────────
		if (!fCodeLang.empty()) {
			md::Run langRun;
			langRun.text     = fCodeLang + "\n";
			langRun.hasColor = true;
			langRun.color    = {120, 120, 140, 255};
			langRun.italic   = true;
			langRun.monospace = true;
			fMdRenderer->AppendRun(langRun);
		}

		// ── Syntax-highlighted body ───────────────────────────────────────
		// Split the accumulated buffer into lines and tokenise each one.
		// Each token span becomes its own md::Run so BTextView renders it
		// in the correct colour.  Adjacent spans of the same kind are
		// already merged by syntax::Tokenise's push() helper, so the
		// run count is minimal.
		const std::string& buf = fCodeBuffer;
		size_t lineStart = 0;
		while (lineStart <= buf.size()) {
			const size_t nl = buf.find('\n', lineStart);
			const bool   atEnd = (nl == std::string::npos);
			const std::string line = atEnd
			    ? buf.substr(lineStart)
			    : buf.substr(lineStart, nl - lineStart + 1); // include '\n'

			if (!line.empty()) {
				// Tokenise without the trailing newline, then re-attach it.
				const std::string bare = (line.back() == '\n')
				    ? line.substr(0, line.size() - 1)
				    : line;

				const auto spans = syntax::Tokenise(fCodeLang, bare);
				for (const auto& span : spans) {
					md::Run r;
					r.text      = span.text;
					r.monospace = true;
					r.hasColor  = true;
					TokenStyle(span.kind, r.color, r.bold);
					fMdRenderer->AppendRun(r);
				}
				// Re-emit the newline as a plain monospace run so the
				// colour doesn't bleed into the next line's background.
				if (line.back() == '\n') {
					md::Run nlRun;
					nlRun.text      = "\n";
					nlRun.monospace = true;
					nlRun.hasColor  = true;
					nlRun.color     = {200, 200, 160, 255};
					fMdRenderer->AppendRun(nlRun);
				}
			}

			if (atEnd) break;
			lineStart = nl + 1;
		}

		// Trailing blank line to separate the block from the next paragraph.
		md::Run sep;
		sep.text = "\n";
		fMdRenderer->AppendRun(sep);

		// The block now occupies [blockStart, here). Store the raw source
		// rather than the rendered text: the latter carries the language
		// label and would paste back with the highlighting's line breaks.
		CodeBlock cb;
		cb.start = blockStart;
		cb.end   = fOutput->TextLength();
		cb.text  = fCodeBuffer;
		cb.lang  = fCodeLang;
		if (cb.end > cb.start) fCodeBlocks.push_back(std::move(cb));

		if (stick) fMdRenderer->ScrollToEnd();
	} else {
		_AppendText(fCodeBuffer);
	}

	_SettleScroll(stick);
	fCodeBuffer.clear();
	fCodeLang.clear();
}


void ChatTabView::SendTurn()
{
	const char* raw = fInput->Text();
	if (!raw || raw[0] == '\0') return;
	std::string userText(raw);

	// The GUI has no slash commands — everything the CLI exposes via
	// /commands is available through the menus here. Any text starting with
	// '/' is sent verbatim as a normal turn.

	fInput->SetText("");
	if (userText == std::string(raw)) fInput->PushHistory(userText);

	// If this is the first turn, set the conversation topic for the title.
	if (fSession->Topic().empty()) {
		fSession->SetTopic(userText.size() > 60
		    ? userText.substr(0, 57) + "\xE2\x80\xA6"
		    : userText);
	}

	// Emit user label + text into the output.
	AppendWithColor(fOutput, "\nyou \xE2\x96\xB8 ", kColorUserLabel, fZoomFactor);   // ▸
	_AppendText(userText + "\n");
	AppendWithColor(fOutput, _AssistantLabel(), kColorModelLabel, fZoomFactor);

	// Sending is an explicit "show me this exchange" action: snap to the
	// bottom and disable the jump button so streaming follows the reply.
	ScrollToBottom();
	if (fJumpBtn) fJumpBtn->SetEnabled(false);

	_LaunchWorker(userText);
}


void ChatTabView::_LaunchWorker(const std::string& userText)
{
	_DismissWelcome();

	fSession->PendingUserText().clear();
	fSession->PendingAssistantText().clear();
	fSession->PendingUserText() = userText;
	fInCodeBlock     = false;
	fCodeBuffer.clear();
	fLineBuffer.clear();
	fInWebFetch      = false;
	fWebFetchBuf.clear();

	_SetBusy(true);

	// Record turn start time and reset tool counter for this turn.
	fTurnStartTime = system_time();
	fToolsUsed     = 0;

	// Start spinner timer (80ms ticks).
	_SpinnerStart();
	BMessage tickMsg(gui::MSG_TICK);
	fSpinnerTimer = new BMessageRunner(BMessenger(this), &tickMsg, 80000LL);

	// The session composes the outgoing array (history + this turn's user
	// message, plus any dropped images) and spawns the worker.
	fAutoCompacts = 0;   // the user spoke: automatic compaction may run again
	fSession->StartTurn(userText);
}


// Run /compact: ask Claude to (1) persist file summaries via WriteAttr and
// (2) summarize the conversation, then replace the underlying context with
// the summary while leaving the on-screen transcript intact. Mirrors the
// CLI's /compact (commands.cpp), reusing the worker + GuiSink so the
// summary streams into the chat like a normal reply.
void ChatTabView::LaunchCompact(const char* reason)
{
	if (fSession->IsBusy()) return;          // a turn is already running
	if (fSession->Messages().empty()) {
		if (reason == nullptr) _AppendToolLine("[nothing to compact]\n");
		else fSession->DropRetry();
		return;
	}

	_DismissWelcome();

	// Visible markers in the scrollback so the user sees what happened.
	if (reason == nullptr)
		AppendWithColor(fOutput, "\nyou \xE2\x96\xB8 /compact\n", kColorUserLabel);
	else
		_AppendToolLine(std::string("\n\xE2\x86\xBB compacting automatically: ")
			+ reason + "\n");
	AppendWithColor(fOutput, _AssistantLabel(), kColorModelLabel, fZoomFactor);

	fSession->PendingUserText().clear();
	fSession->PendingAssistantText().clear();
	fInCodeBlock = false;
	fCodeBuffer.clear();
	fLineBuffer.clear();
	fInWebFetch = false;
	fWebFetchBuf.clear();

	_SetBusy(true);
	fTurnStartTime = system_time();
	fToolsUsed     = 0;

	_SpinnerStart();
	BMessage tickMsg(gui::MSG_TICK);
	fSpinnerTimer = new BMessageRunner(BMessenger(this), &tickMsg, 80000LL);

	fSession->StartCompact();
}


// Resend the message a "prompt is too long" rejection held back, now that
// the history has been compacted. The message is already on screen from
// when it was typed, so only a marker and a fresh assistant label are
// added. Same idle -> busy setup as LaunchCompact.
void ChatTabView::_StartRetry()
{
	if (!fSession->HasRetry()) return;

	_AppendToolLine("\xE2\x86\xBB resending your message\n");
	AppendWithColor(fOutput, _AssistantLabel(), kColorModelLabel, fZoomFactor);

	fInCodeBlock = false;
	fCodeBuffer.clear();
	fLineBuffer.clear();
	fInWebFetch = false;
	fWebFetchBuf.clear();

	_SetBusy(true);
	fTurnStartTime = system_time();
	fToolsUsed     = 0;

	_SpinnerStart();
	BMessage tickMsg(gui::MSG_TICK);
	fSpinnerTimer = new BMessageRunner(BMessenger(this), &tickMsg, 80000LL);

	fSession->StartRetry();
}


// Run a skill from the Skills menu: expand it exactly as the CLI's
// /skill-name does (including {{args}} and !`cmd`) and send the result as
// a normal user turn. This is the GUI's manual invocation path — the model
// can also reach the same skills autonomously via the Skill tool.
void ChatTabView::RunSkill(const std::string& name)
{
	if (fSession->IsBusy()) return;

	// Resolve and expand against this conversation's project — the set
	// the menu was built from — not the process-wide default.
	skills::ScopedSkills scope(skills::ForProject(fSession->ProjectDir()));

	// A skill whose body runs shell gets an explicit confirmation here.
	// Typing /skill-name in the CLI is itself the consent; picking a menu
	// item is a weaker signal, and the commands are worth seeing first.
	if (skills::BodyRunsShell(name)) {
		std::string body = "The skill \"" + name + "\" runs shell commands "
		                   "when expanded:\n\n";
		nlohmann::json in;
		in["name"] = name;
		body += tools::Preview("Skill", in);
		body += "\nRun it?";
		BAlert* confirm = new BAlert("Run Skill", body.c_str(),
		    "Cancel", "Run", nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		confirm->SetShortcut(0, B_ESCAPE);
		if (confirm->Go() != 1) return;
	}

	bool found = false;
	const std::string expanded = skills::Expand(name, std::string(), found);
	if (!found || expanded.empty()) {
		_AppendToolLine("[skill '" + name + "' could not be expanded]\n");
		return;
	}

	_DismissWelcome();
	AppendWithColor(fOutput, "\nyou \xE2\x96\xB8 ", kColorUserLabel, fZoomFactor);
	_AppendText("/" + name + "\n");
	AppendWithColor(fOutput, _AssistantLabel(), kColorModelLabel, fZoomFactor);

	_LaunchWorker(expanded);
}


// Tools > Learn a Skill…: distil a reusable Agent Skill from whatever the
// user names — a directory, a URL, pasted notes — or, when the field is
// left empty, from the conversation so far. Mirrors the CLI's /learn.
//
// The GUI has no slash commands (see SendTurn), so this menu item is the
// only surface for /learn here. It runs as a normal turn: learn::BuildPrompt
// returns one instruction and the model does the work with the tools it
// already has, writing the SKILL.md via the Write tool.
void ChatTabView::LaunchLearn()
{
	if (fSession->IsBusy()) return;          // a turn is already running

	// Ask what to learn from. An empty field is meaningful here (= "this
	// conversation"), so we distinguish it from Cancel via the out-param
	// rather than by testing the returned string for emptiness.
	RenameModal* modal = new RenameModal(
		"",
		"Learn a Skill",
		"Sources or focus (blank = this conversation):",
		"Learn",
		gui::ScalePx(460));
	bool accepted = false;
	const std::string request = modal->Go(&accepted);   // self-quits
	if (!accepted) return;                              // Cancel / Esc / close

	// Blank field means "distil the conversation" — which needs one to exist.
	if (request.empty() && fSession->Messages().empty()) {
		BAlert* none = new BAlert("Learn a Skill",
		    "There is no conversation yet to learn from.\n\n"
		    "Either have a conversation first, or name a directory, "
		    "file, or URL to learn from.",
		    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
		none->SetType(B_INFO_ALERT);
		none->Go();
		return;
	}

	_DismissWelcome();

	// Visible markers in the scrollback so the turn reads like any other.
	AppendWithColor(fOutput, "\nyou \xE2\x96\xB8 ", kColorUserLabel, fZoomFactor);
	_AppendText(request.empty()
		? std::string("Learn a skill from this conversation\n")
		: std::string("Learn a skill: " + request + "\n"));
	AppendWithColor(fOutput, _AssistantLabel(), kColorModelLabel, fZoomFactor);

	fSession->PendingUserText().clear();
	fSession->PendingAssistantText().clear();
	fInCodeBlock = false;
	fCodeBuffer.clear();
	fLineBuffer.clear();
	fInWebFetch = false;
	fWebFetchBuf.clear();

	_SetBusy(true);
	fTurnStartTime = system_time();
	fToolsUsed     = 0;

	_SpinnerStart();
	BMessage tickMsg(gui::MSG_TICK);
	fSpinnerTimer = new BMessageRunner(BMessenger(this), &tickMsg, 80000LL);

	fSession->StartLearn(request);
}


void ChatTabView::CancelTurn()
{
	fSession->Cancel();
	// _SetBusy(false) happens when MSG_WORKER_DONE arrives.
}


void ChatTabView::NewChat()
{
	CancelTurn();
	ClearOutput();
	fSession->Reset();
	if (fTokenBar) {
		fTokenBar->SetTokens(0, fContextWindow);
		fTokenBar->SetStats(0, 0, 0);
	}
	_NotifyWindowStateChanged();

	// Always restore the input to a ready state — CancelTurn() only
	// requests interruption and leaves _SetBusy(false) to MSG_WORKER_DONE,
	// but if no worker was running the input would stay disabled/hidden.
	_SetBusy(false);
}


void ChatTabView::ClearOutput()
{
	fOutput->SetText("");
	// Remove all embedded code views.
	for (BView* v : fCodeViews) {
		fOutput->RemoveChild(v);
		delete v;
	}
	fCodeViews.clear();
	// The ranges describe offsets into a buffer that no longer exists.
	fCodeBlocks.clear();
	// Reset the TextRect to fit the now-empty view.
	fOutput->SetTextRect(fOutput->Bounds().InsetByCopy(4, 4));
	// The buffer is empty; keep the user's chosen factor so new text is
	// inserted pre-scaled to it. fAppliedZoom tracks the buffer's uniform
	// zoom (nothing on screen, so it equals the current factor).
	fAppliedZoom = fZoomFactor;
	if (fMdRenderer) fMdRenderer->SetZoom(fZoomFactor);

	// The output is empty again — bring back the welcome splash with the
	// app icon and greeting, just as on a fresh window.
	if (fWelcome != nullptr && fWelcome->IsHidden())
		fWelcome->Show();
}


// ── Deferred prompts (docs/TABS_PLAN.md §13.4a) ────────────────────────────

bool
ChatTabView::_DeferPromptIfBackground(BMessage* msg, ChatSession::Awaiting kind)
{
	// IsHidden() is the front-tab test: the tab views are cards in a
	// BCardLayout, which hides every item except the visible one. Asking
	// the layout directly would mean holding a ChatWindow*, which this
	// class deliberately never does.
	if (!IsHidden()) return false;      // front tab: today's path, unchanged
	if (msg == nullptr || !fSession)    return false;

	fSession->PendingPrompt() = *msg;   // BMessage copies its data
	fSession->SetAwaitingInput(kind);

	// Repaints the tab badge and the tree row via the window's existing
	// MSG_TAB_STATE → RefreshTabLabels path. No new plumbing.
	_NotifyWindowStateChanged();
	return true;
}


void
ChatTabView::_ClearAwaitingInput()
{
	if (!fSession) return;
	if (fSession->AwaitingInput() == ChatSession::Awaiting::kNone) return;
	fSession->SetAwaitingInput(ChatSession::Awaiting::kNone);
	fSession->ClearPendingPrompt();
	_NotifyWindowStateChanged();
}


void
ChatTabView::_PresentPendingPrompt()
{
	if (!fSession) return;
	// The selection can change again between the post and this dispatch.
	// Leave the prompt parked; the next selection will present it.
	if (IsHidden()) return;

	const ChatSession::Awaiting kind = fSession->AwaitingInput();
	if (kind == ChatSession::Awaiting::kNone) return;

	// Take a copy and clear the parking spot before presenting: the
	// handlers below block on an alert, and re-entering with the request
	// still parked would let it be presented twice. The attention state
	// itself stays set until the reply is delivered, so the badge persists
	// for as long as the question is unanswered.
	BMessage request(fSession->PendingPrompt());
	fSession->ClearPendingPrompt();

	if (kind == ChatSession::Awaiting::kPermission)
		_HandlePermRequest(&request);
	else
		_HandleChoiceRequest(&request);
}


// ── Transcript clipboard ───────────────────────────────────────────────────

// Replace the clipboard's contents with `text`. Returns false if the
// clipboard could not be locked, which is not worth surfacing to the user
// — it means something else holds it for the moment.
bool ChatTabView::_ToClipboard(const std::string& text)
{
	if (text.empty()) return false;
	if (be_clipboard == nullptr || !be_clipboard->Lock()) return false;

	bool ok = false;
	be_clipboard->Clear();
	if (BMessage* clip = be_clipboard->Data()) {
		clip->AddData("text/plain", B_MIME_TYPE, text.data(), text.size());
		ok = (be_clipboard->Commit() == B_OK);
	}
	be_clipboard->Unlock();
	return ok;
}


bool ChatTabView::HasSelection() const
{
	if (fOutput == nullptr) return false;
	int32 start = 0, end = 0;
	fOutput->GetSelection(&start, &end);
	return end > start;
}


void ChatTabView::CopySelection()
{
	if (fOutput == nullptr) return;
	int32 start = 0, end = 0;
	fOutput->GetSelection(&start, &end);
	if (end <= start) return;

	std::string out(static_cast<size_t>(end - start), '\0');
	fOutput->GetText(start, end - start, &out[0]);
	_ToClipboard(out);
}


void ChatTabView::SelectAllText()
{
	if (fOutput != nullptr) fOutput->SelectAll();
}


// The whole conversation as Markdown — the same serialization the export
// panel writes, so what you paste matches what you would have saved.
void ChatTabView::CopyTranscriptAsMarkdown()
{
	if (!fSession) return;
	_ToClipboard(transcript::ToMarkdown(
		fSession->Topic(), fSession->Model(), fSession->TurnCount(),
		fSession->Messages()));
}


int ChatTabView::_CodeBlockAt(int32 offset) const
{
	for (size_t i = 0; i < fCodeBlocks.size(); ++i) {
		if (offset >= fCodeBlocks[i].start && offset < fCodeBlocks[i].end)
			return static_cast<int>(i);
	}
	return -1;
}


void ChatTabView::_ShowTranscriptMenu(const BMessage* msg)
{
	if (msg == nullptr) return;

	int32 offset = 0;
	BPoint where;
	msg->FindInt32("offset", &offset);
	if (msg->FindPoint("where", &where) != B_OK) return;

	int32 selStart = 0, selEnd = 0;
	msg->FindInt32("sel_start", &selStart);
	msg->FindInt32("sel_end",   &selEnd);
	const bool hasSelection = selEnd > selStart;

	BPopUpMenu* menu = new BPopUpMenu("transcript", false, false);

	BMenuItem* copy = new BMenuItem("Copy",
	    new BMessage(gui::MSG_COPY_SELECTION), 'C');
	copy->SetEnabled(hasSelection);
	menu->AddItem(copy);

	// The block under the pointer, if any. Offered above the generic
	// actions because it is the specific thing that was clicked.
	const int block = _CodeBlockAt(offset);
	if (block >= 0) {
		std::string label = "Copy Code Block";
		if (!fCodeBlocks[block].lang.empty())
			label += " (" + fCodeBlocks[block].lang + ")";
		BMessage* m = new BMessage(gui::MSG_COPY_CODE);
		m->AddInt32("index", block);
		menu->AddItem(new BMenuItem(label.c_str(), m));
	}

	menu->AddSeparatorItem();
	menu->AddItem(new BMenuItem("Select All",
	    new BMessage(gui::MSG_SELECT_ALL), 'A'));
	menu->AddItem(new BMenuItem("Copy Conversation as Markdown",
	    new BMessage(gui::MSG_COPY_MARKDOWN)));

	menu->SetTargetForItems(this);
	menu->SetAsyncAutoDestruct(true);
	menu->Go(where, true, true, true);
}


void ChatTabView::_HandlePermRequest(BMessage* msg)
{
	// A prompt for a tab that is not in front is parked, not shown. Showing
	// it here would call BAlert::Go() on the window thread, which pumps
	// redraws but dispatches no messages — stalling the whole window's
	// message loop, including the front tab's streaming and the tab strip
	// you would need in order to work out what the prompt is even about
	// (docs/TABS_PLAN.md §13.4a). The worker stays parked meanwhile, which
	// is exactly the state the badge advertises.
	if (_DeferPromptIfBackground(msg, ChatSession::Awaiting::kPermission))
		return;

	const char* tool    = nullptr;
	const char* preview = nullptr;
	msg->FindString("tool",    &tool);
	msg->FindString("preview", &preview);

	const std::string toolName = tool ? tool : "(unknown)";

	std::string body = "Allow tool: ";
	body += toolName;
	if (preview && preview[0]) {
		body += "\n\n";
		const std::string pv(preview);
		body += (pv.size() > 400) ? pv.substr(0, 400) + "\xE2\x80\xA6" : pv;
	}

	// Three-button alert:
	//   button 0 (B_ESCAPE shortcut) — Deny
	//   button 1                     — Allow once
	//   button 2                     — Always allow this tool (session)
	//
	// "Always allow" adds the tool name to api::AlwaysAllowed(), the
	// same session-scoped allowlist the CLI uses. Subsequent calls to
	// the same tool short-circuit in GuiSink::AskPermission and never
	// reach this dialog again. (The blanket "⚡ Allow All" / ludicrous
	// mode lives in the Tools menu for users who want it.)
	//
	// The worker thread is parked on fPermSem while this runs, so
	// mutating api::AlwaysAllowed() here is race-free.
	std::string alwaysLabel = "Always allow " + toolName;
	BAlert* alert = new BAlert("Tool Permission", body.c_str(),
	    "Deny", "Allow Once", alwaysLabel.c_str(),
	    B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetShortcut(0, B_ESCAPE);
	const int32 choice = alert->Go();

	if (choice == 2) {
		// Add to the session allowlist so this tool is never prompted
		// again for the rest of the session.
		api::AlwaysAllowed().insert(toolName);
		_AppendToolLine("\xE2\x9C\x93 " + toolName
			+ " allowed for this session\n");
		if (fSession->Sink()) fSession->Sink()->DeliverPermissionReply(true);
	} else {
		// choice 1 = allow once; choice 0 / Esc = deny.
		if (fSession->Sink()) fSession->Sink()->DeliverPermissionReply(choice == 1);
	}
	_ClearAwaitingInput();
}


void ChatTabView::_HandleChoiceRequest(BMessage* msg)
{
	// Same deferral as _HandlePermRequest: AskChoice shares the sink's
	// semaphore with AskPermission and blocks the window thread in exactly
	// the same way, so covering only one of the two would move the bug
	// rather than fix it (docs/TABS_PLAN.md §13.4a).
	if (_DeferPromptIfBackground(msg, ChatSession::Awaiting::kChoice))
		return;

	const char* prompt = nullptr;
	msg->FindString("prompt", &prompt);

	std::vector<std::string> options;
	const char* opt = nullptr;
	for (int32 i = 0; msg->FindString("options", i, &opt) == B_OK; ++i)
		options.emplace_back(opt ? opt : "");

	if (options.empty()) {
		if (fSession->Sink()) fSession->Sink()->DeliverChoiceReply(-1);
		_ClearAwaitingInput();
		return;
	}

	const std::string promptStr = prompt && prompt[0] ? prompt : "Choose an option";

	int chosen = -1;
	if (options.size() <= 3) {
		// Native BAlert handles up to three buttons. Button order matches
		// option order (button 0 = option 0). Esc cancels to -1.
		BAlert* alert = new BAlert("Choose", promptStr.c_str(),
		    options.size() > 0 ? options[0].c_str() : nullptr,
		    options.size() > 1 ? options[1].c_str() : nullptr,
		    options.size() > 2 ? options[2].c_str() : nullptr,
		    B_WIDTH_AS_USUAL, B_OFFSET_SPACING, B_INFO_ALERT);
		alert->SetShortcut(options.size() - 1, B_ESCAPE);
		chosen = static_cast<int>(alert->Go());
	} else {
		// More than three options — use the scrolling button modal.
		ChoiceModal* modal = new ChoiceModal(promptStr, options);
		chosen = modal->Go();   // deletes itself via Quit()
	}

	if (fSession->Sink()) fSession->Sink()->DeliverChoiceReply(chosen);
	_ClearAwaitingInput();
}


void ChatTabView::_SetBusy(bool busy)
{
	if (busy) {
		fSend->Hide();
		fStop->Show();
	} else {
		fStop->Hide();
		fSend->Show();
		fInput->MakeFocus(true);
	}
	// The input stays enabled, dark, and cyan throughout — busy state no
	// longer disables or recolours it (type-ahead friendly; matches the
	// CLI which keeps the prompt live). Progress is shown by the in-chat
	// spinner instead.
}


// Look up the active model's per-million-token pricing and hand it to
// the token bar so it can show a running cost estimate. Uses the
// built-in fallback price table (config "prices" overrides aren't
// plumbed into the GUI yet).
void ChatTabView::UpdateTokenBarPrice()
{
	if (!fTokenBar) return;
	const models::PriceEntry price =
		models::GetPrice(fSession->Model(), nlohmann::json());
	fTokenBar->SetPrice(price.input, price.output);
	// Same hook, same trigger: every caller of this (model pick, tab switch,
	// session restore) is exactly when the displayed model can change.
	fTokenBar->SetModel(fSession->Model());

	// The context window the bar measures against. The CLI has always
	// resolved this properly for its auto-compact check; the bar was
	// using the max *output* tokens as the denominator, which is a
	// different number roughly twenty-five times smaller.
	fContextWindow = models::DetectContextWindow(fSession->Model(),
		config::Load().compact_context_window);
	if (fContextWindow <= 0) fContextWindow = 200000;
}


// Extract displayable plain text from a message "content" field. A bare
// string is returned as-is; an array of blocks yields the concatenated
// "text" blocks (image and tool_use blocks are skipped).
static std::string PlainTextFromContent(const nlohmann::json& content)
{
	if (content.is_string())
		return content.get<std::string>();
	if (!content.is_array())
		return std::string();

	std::string out;
	for (const auto& block : content) {
		if (!block.is_object()) continue;
		if (block.value("type", std::string()) == "text") {
			if (!out.empty()) out += "\n";
			out += block.value("text", std::string());
		}
	}
	return out;
}


// Serialize the conversation to a Markdown file. The serialization itself
// lives in transcript::ToMarkdown (pure, unit-tested); this method keeps
// only the BFile write and the Tracker MIME stamp.
void ChatTabView::ExportTranscript(const std::string& path)
{
	const std::string out = transcript::ToMarkdown(
		fSession->Topic(), fSession->Model(), fSession->TurnCount(), fSession->Messages());

	BFile file(path.c_str(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK) {
		BAlert* alert = new BAlert("Export failed",
		    "Could not write the transcript to that location.",
		    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
		return;
	}
	file.Write(out.data(), out.size());

	// Stamp a text MIME type so Tracker opens it sensibly.
	BNodeInfo nodeInfo(&file);
	nodeInfo.SetType("text/markdown");

	_AppendToolLine("\xE2\x9C\x93 transcript exported to " + path + "\n");
}


// delta: +1 = zoom in, -1 = zoom out, 0 = reset to 100%.
void ChatTabView::Zoom(int delta)
{
	// 5% per step gives fine-grained zoom control; the range spans 60%–250%.
	constexpr float kStep = 0.05f;
	constexpr float kMin  = 0.6f;
	constexpr float kMax  = 2.5f;

	if (delta == 0) {
		fZoomFactor = 1.0f;
	} else {
		fZoomFactor += (delta > 0 ? kStep : -kStep);
		if (fZoomFactor < kMin) fZoomFactor = kMin;
		if (fZoomFactor > kMax) fZoomFactor = kMax;
	}
	// Rescale text already on screen to the new factor, and make the
	// renderer emit future streamed runs pre-scaled so new replies match.
	_ApplyZoom();
	if (fMdRenderer) fMdRenderer->SetZoom(fZoomFactor);
}


// Rescale all on-screen text from the previously-applied zoom
// (fAppliedZoom) to the current one (fZoomFactor). Because new text is now
// inserted pre-scaled to fZoomFactor by the renderer and AppendWithColor,
// the whole buffer is always at a single uniform zoom, so one incremental
// rescale by (fZoomFactor / fAppliedZoom) covers everything. Relative sizes
// the markdown renderer chose (headings vs body) are preserved because each
// run is scaled multiplicatively. Called only from Zoom().
void ChatTabView::_ApplyZoom()
{
	if (!fOutput) return;
	const int32 len = fOutput->TextLength();
	if (len <= 0) { fAppliedZoom = fZoomFactor; return; }

	// Incremental ratio from the last applied zoom to the new one.
	const float ratio = (fAppliedZoom > 0.0f) ? (fZoomFactor / fAppliedZoom)
	                                           : fZoomFactor;
	if (ratio != 1.0f) {
		text_run_array* runs = fOutput->RunArray(0, len);
		if (runs) {
			for (int32 i = 0; i < runs->count; ++i)
				runs->runs[i].font.SetSize(runs->runs[i].font.Size() * ratio);
			fOutput->SetRunArray(0, len, runs);
			free(runs);
		}
	}

	fAppliedZoom = fZoomFactor;
	fOutput->Invalidate();
}


bool ChatTabView::LoadSession(const std::string& path)
{
	_DismissWelcome();
	if (path.empty()) return false;
	// An empty transcript is legitimate: a person exists from the moment
	// they are created, before their first turn. session::Load() returns
	// an empty array for an unreadable file too, so readability is probed
	// through LoadSettings, which fails only when the file cannot be read.
	// Refusing here used to leave the tab on a fresh, nameless session, so
	// the person's first turn saved to a NEW file with no role or name.
	session::SessionSettings probe;
	if (!session::LoadSettings(path, probe)) {
		// Say so, loudly. A tab created for a file that cannot be read
		// used to sit there as an empty "New chat" with nothing in the
		// log — indistinguishable from a person with no turns yet — and
		// the corrupt file went unnoticed until someone probed it.
		config::LogLine("session: cannot read " + path
			+ " (BMessage unflatten failed; file damaged or truncated)");
		BAlert* alert = new BAlert("Session unreadable",
			("The saved conversation could not be read:\n\n" + path
			 + "\n\nThe file is damaged or truncated. It has been left "
			 "in place; the tab stays empty.").c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_STOP_ALERT);
		alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
		alert->Go(nullptr);   // asynchronous: don't block the window thread
		return false;
	}
	nlohmann::json loaded = session::Load(path);

	// Cancel any running worker first.
	CancelTurn();
	ClearOutput();

	// ChatSession adopts the history and the stored per-session settings
	// (model, system prompt, working dir, max-tokens) so continuing the
	// conversation uses the context it was created with. Absent fields in
	// older files keep the session's current values.
	fSession->Load(path);
	// Reflect the restored values in the window's chrome. The settings
	// dialog and the model menu belong to the window, so this is a request,
	// not a direct poke: the window re-reads the front tab's session and
	// syncs title, dialog fields and model checkmark in one place.
	_NotifyWindowStateChanged();
	// Refresh the cost estimate for the restored model.
	UpdateTokenBarPrice();

	// Replay the conversation into the output view so the user can see it.
	for (const auto& turn : fSession->Messages()) {
		if (!turn.is_object()) continue;
		const std::string role = turn.value("role", "");

		// Sessions that used tools store "content" as an array of
		// content blocks (text / tool_use / tool_result), not a plain
		// string. Flatten it to displayable text; calling
		// turn.value("content", "") on an array throws type_error.302
		// and aborts the whole app.
		std::string content;
		if (turn.contains("content")) {
			const nlohmann::json& c = turn["content"];
			if (c.is_string()) {
				content = c.get<std::string>();
			} else if (c.is_array()) {
				for (const auto& block : c) {
					if (!block.is_object()) continue;
					const std::string type = block.value("type", "");
					if (type == "text") {
						content += block.value("text", "");
					} else if (type == "tool_use") {
						content += "\n> \xF0\x9F\x94\xA7 tool call: "
						         + block.value("name", "?") + "\n";
					} else if (type == "tool_result") {
						const auto& rc = block.contains("content")
							? block["content"] : nlohmann::json();
						if (rc.is_string())
							content += rc.get<std::string>();
						else if (rc.is_array())
							for (const auto& cb : rc)
								if (cb.is_object()
								    && cb.value("type", "") == "text")
									content += cb.value("text", "");
					}
				}
			}
		}
		if (content.empty()) continue;

		if (role == "user") {
			if (fSession->Topic().empty()) {
				fSession->SetTopic(content.size() > 60
				    ? content.substr(0, 57) + "\xE2\x80\xA6"
				    : content);
			}
			AppendWithColor(fOutput, "\nyou \xE2\x96\xB8 ", kColorUserLabel, fZoomFactor);
			_AppendText(content + "\n");
			fSession->SetTurnCount(fSession->TurnCount() + 1);
		} else if (role == "assistant") {
			AppendWithColor(fOutput, _AssistantLabel(), kColorModelLabel, fZoomFactor);
			if (fMdRenderer) {
				fMdRenderer->Write(content);
				fMdRenderer->Flush();
			} else {
				_AppendText(content + "\n");
			}
		}
	}

	_NotifyWindowStateChanged();
	ScrollToBottom();
	fInput->MakeFocus(true);

	// Apply the current zoom to the replayed transcript.
	if (fZoomFactor != 1.0f) _ApplyZoom();

	// Loaded sessions don't carry token totals. An empty gauge would mean
	// a 96k-token conversation looked identical to a fresh one until the
	// first turn had already been paid for, so the context is estimated
	// from the history now and replaced by the real count the moment a
	// turn reports one.
	fSession->ResetTokens();
	if (fTokenBar) {
		fTokenBar->SetTokens(_EstimateContextTokens(), fContextWindow);
		fTokenBar->SetStats(fSession->TurnCount(), 0, 0);
	}
	return true;
}


// A rough token count for the conversation as it stands, for the one
// moment a real count is not available: a session just loaded from disk.
//
// Four bytes per token is the usual rule of thumb for English prose and
// is wrong in both directions for code and for other languages — but the
// question it answers is "is this conversation nearly full", where being
// 20% out changes nothing and showing zero misleads completely.
int ChatTabView::_EstimateContextTokens() const
{
	if (fSession == nullptr) return 0;
	size_t bytes = 0;
	const nlohmann::json& messages = fSession->Messages();
	if (messages.is_array()) {
		for (const auto& m : messages)
			bytes += m.dump().size();
	}
	bytes += fSession->SystemPrompt().size();
	return static_cast<int>(bytes / 4);
}


void ChatTabView::ShowMarkdownDemo()
{
	_DismissWelcome();

	// Emit a user "question" label so the demo looks like a real turn.
	AppendWithColor(fOutput, "\nyou \xE2\x96\xB8 ", kColorUserLabel, fZoomFactor);
	_AppendText("Show me a markdown rendering demo\n");
	AppendWithColor(fOutput, _AssistantLabel(), kColorModelLabel, fZoomFactor);

	// ── Rich markdown sample ─────────────────────────────────────────────────
	// Every feature supported by md::MdRenderer is exercised here so the
	// developer can visually verify the renderer at a glance.
	static const char kDemo[] =
		// H1 heading
		"# Markdown Rendering Demo\n"
		"\n"
		"Welcome to the **Claude GUI** markdown renderer. "
		"This demo exercises every feature supported by `md::MdRenderer`.\n"
		"\n"
		// H2 heading
		"## Inline Formatting\n"
		"\n"
		"You can write **bold text**, *italic text*, or `inline code` "
		"within a paragraph. Links look like this: "
		"[Haiku OS](https://www.haiku-os.org). "
		"Combinations like **bold and *nested italic*** fall back gracefully.\n"
		"\n"
		// H3 heading
		"### Emphasis Variants\n"
		"\n"
		"- __double-underscore bold__\n"
		"- _single-underscore italic_\n"
		"- `backtick code` in a list item\n"
		"- Plain text for comparison\n"
		"\n"
		// Horizontal rule
		"---\n"
		"\n"
		// H2
		"## Lists\n"
		"\n"
		"**Unordered** (hyphen markers):\n"
		"\n"
		"- Haiku R1 beta 4\n"
		"- Haiku R1 beta 5\n"
		"- Haiku R1 (upcoming stable release)\n"
		"\n"
		"**Ordered** list:\n"
		"\n"
		"1. Clone the repository\n"
		"2. Run `make` to build\n"
		"3. Run `make test` to verify\n"
		"4. Enjoy native Claude on Haiku!\n"
		"\n"
		"**Nested** unordered list (two-space indent):\n"
		"\n"
		"- Widgets\n"
		"  - BTextView\n"
		"  - BButton\n"
		"  - BScrollView\n"
		"- Layout\n"
		"  - BGroupLayout\n"
		"  - BLayoutBuilder\n"
		"\n"
		// Horizontal rule
		"---\n"
		"\n"
		// H2
		"## Blockquote\n"
		"\n"
		"> *\"The best way to predict the future is to invent it.\"*\n"
		"> \xE2\x80\x94 Alan Kay\n"  // — Alan Kay
		"\n"
		// H2
		"## Headings at Every Level\n"
		"\n"
		"# H1 \xE2\x80\x94 golden, large\n"    // em dash
		"## H2 \xE2\x80\x94 sky-blue, medium\n"
		"### H3 \xE2\x80\x94 soft-green, slight\n"
		"\n"
		// H2
		"## Table\n"
		"\n"
		"| Language   | Paradigm     | Year |\n"
		"| ---------- | ------------ | ---- |\n"
		"| C++        | Multi-paradigm | 1985 |\n"
		"| Python     | Imperative   | 1991 |\n"
		"| Rust       | Systems      | 2010 |\n"
		"| Haskell    | Functional   | 1990 |\n"
		"\n"
		// H2
		"## Horizontal Rules\n"
		"\n"
		"Three variants all render as the same box-drawing separator:\n"
		"\n"
		"---\n"
		"\n"
		"***\n"
		"\n"
		"___\n"
		"\n"
		// H2
		"## Code Block (via ChatWindow fence handler)\n"
		"\n"
		"Fenced code blocks (` ``` `) are handled upstream by `_ProcessChunk` "
		"and `_FlushCodeBlock`, then rendered as monospace styled runs:\n"
		"\n"
		"```cpp\n"
		"// Say hello from Haiku!\n"
		"#include <stdio.h>\n"
		"int main() {\n"
		"    printf(\"Hello from Haiku!\\n\");\n"
		"    return 0;\n"
		"}\n"
		"```\n"
		"\n"
		// Closing paragraph
		"---\n"
		"\n"
		"That covers **all** features. "
		"Use **Help \xE2\x86\x92 Show Markdown Demo** any time to re-run this. "  // →
		"Happy hacking on Haiku! \xF0\x9F\x90\xBE\n";  // 🐾

	if (fMdRenderer) {
		fMdRenderer->Write(kDemo);
		fMdRenderer->Flush();
	} else {
		_AppendText(kDemo);
	}
	ScrollToBottom();
}


void ChatTabView::InsertFileContent(const std::string& path)
{
	// ── Image files become base64 `image` content blocks ─────────────────────
	// Anthropic supports JPEG / PNG / GIF / WebP up to ~5 MB each. We read
	// the raw bytes, base64-encode them, and stash them in fSession->PendingImages() so
	// _LaunchWorker can emit them as image blocks alongside the text. A chip
	// is inserted into the input so the user sees the attachment.
	if (const std::string mediaType = ImageMediaType(path); !mediaType.empty()) {
		constexpr off_t kMaxImageBytes = 5 * 1024 * 1024;
		BFile imgFile(path.c_str(), B_READ_ONLY);
		if (imgFile.InitCheck() != B_OK) return;
		off_t imgSize = 0;
		imgFile.GetSize(&imgSize);
		if (imgSize <= 0) return;
		if (imgSize > kMaxImageBytes) {
			BAlert* alert = new BAlert("Image too large",
			    "That image exceeds the 5 MB limit and cannot be attached.",
			    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->Go();
			return;
		}
		std::string raw(static_cast<size_t>(imgSize), '\0');
		if (imgFile.Read(&raw[0], raw.size()) <= 0) return;

		fSession->PendingImages().emplace_back(mediaType, Base64Encode(raw));

		// Insert a visible chip and focus the input.
		std::string name = path;
		if (const auto slash = name.rfind('/'); slash != std::string::npos)
			name = name.substr(slash + 1);
		const std::string chip = "\n[\xF0\x9F\x96\xBC image: " + name + "]\n";
		const int32 end = fInput->TextLength();
		fInput->Insert(end, chip.c_str(), static_cast<int32>(chip.size()));
		fInput->Select(fInput->TextLength(), fInput->TextLength());
		fInput->MakeFocus(true);
		return;
	}

	// Read the file — cap at 64 KB to avoid flooding the context.
	constexpr size_t kMaxBytes = 64 * 1024;
	BFile file(path.c_str(), B_READ_ONLY);
	if (file.InitCheck() != B_OK) return;

	off_t size = 0;
	file.GetSize(&size);
	if (size <= 0) return;

	const size_t readLen = static_cast<size_t>(
	    std::min(static_cast<off_t>(kMaxBytes), size));
	std::string content(readLen, '\0');
	if (file.Read(&content[0], readLen) <= 0) return;

	// Detect if the content looks like binary — if more than 10% of
	// the first 512 bytes are non-printable, skip it.
	const size_t sample = std::min(readLen, size_t(512));
	size_t nonPrint = 0;
	for (size_t i = 0; i < sample; ++i) {
		const unsigned char c = static_cast<unsigned char>(content[i]);
		if (c < 32 && c != '\t' && c != '\n' && c != '\r') ++nonPrint;
	}
	if (nonPrint > sample / 10) {
		BAlert* alert = new BAlert("Binary file",
		    "That file appears to be binary and cannot be attached as text.",
		    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
		return;
	}

	// Truncation notice.
	bool truncated = (static_cast<off_t>(readLen) < size);

	// Derive a language hint from the file extension for the fence.
	const std::string spath(path);
	std::string lang;
	const auto dot = spath.rfind('.');
	if (dot != std::string::npos) lang = spath.substr(dot + 1);
	// Map common extensions.
	if (lang == "h" || lang == "cc" || lang == "cxx") lang = "cpp";
	if (lang == "py") lang = "python";
	if (lang == "js") lang = "javascript";
	if (lang == "md") lang = "markdown";
	if (lang == "sh") lang = "bash";

	// Extract just the filename for the header.
	std::string filename = spath;
	const auto slash = spath.rfind('/');
	if (slash != std::string::npos) filename = spath.substr(slash + 1);

	// Build the fenced block to insert.
	std::string block = "\n`" + filename + "`\n";
	block += "```" + lang + "\n";
	block += content;
	if (!content.empty() && content.back() != '\n') block += '\n';
	if (truncated)
		block += "... [truncated at 64 KB]\n";
	block += "```\n";

	// Append to whatever is already in the input.
	const int32 end = fInput->TextLength();
	fInput->Insert(end, block.c_str(), static_cast<int32>(block.size()));
	fInput->Select(fInput->TextLength(), fInput->TextLength());
	fInput->MakeFocus(true);
}


// ---------------------------------------------------------------------------
// Small per-tab surfaces the window drives from its menus
// ---------------------------------------------------------------------------

void
ChatTabView::SetZoomFactor(float z)
{
	fZoomFactor = z;
	_ApplyZoom();
	if (fMdRenderer) fMdRenderer->SetZoom(fZoomFactor);
}


void
ChatTabView::CloseFindBar()
{
	if (fFindBar && !fFindBar->IsHidden()) {
		fFindBar->Hide();
		FocusInput();
	}
}


// Hide/show the entire bottom split item (find bar + input bar), not just the
// input bar inside it — otherwise the empty pane slot stays in the split and
// shows as a grey strip. Hiding the whole pane lets the vertical split give
// its space back to the chat area, so the chat fills to the window's bottom.
void
ChatTabView::ToggleInput()
{
	if (!fInputPane) return;
	// A hand toggle takes the pane out of the role policy's hands for the
	// life of this tab. Otherwise the next chrome resync — a tab switch, a
	// finished turn — would immediately undo it.
	fInputOverridden = true;
	if (fInputPane->IsHidden()) {
		fInputPane->Show();
		FocusInput();
	} else {
		fInputPane->Hide();
	}
	if (fVSplit) {
		fVSplit->InvalidateLayout(true);
		fVSplit->Relayout();
	}
}


bool
ChatTabView::InputVisible() const
{
	return fInputPane != nullptr && !fInputPane->IsHidden();
}


// Apply a visibility decision that is NOT the user's own, so it does not
// set fInputOverridden. Idempotent: the split is only relaid out when the
// state actually changes, because this is called from every chrome resync.
void
ChatTabView::SetInputVisible(bool visible)
{
	if (fInputPane == nullptr) return;
	if (visible == !fInputPane->IsHidden()) return;
	if (visible) fInputPane->Show();
	else         fInputPane->Hide();
	if (fVSplit) {
		fVSplit->InvalidateLayout(true);
		fVSplit->Relayout();
	}
}


void
ChatTabView::SetInputText(const std::string& text)
{
	if (fInput) fInput->SetText(text.c_str());
}


std::string
ChatTabView::InputText() const
{
	return (fInput != nullptr && fInput->Text() != nullptr)
		? std::string(fInput->Text()) : std::string();
}


int32
ChatTabView::TopVisibleOffset() const
{
	if (fOutput == nullptr) return 0;
	return fOutput->OffsetAt(BPoint(0.0f, fOutput->Bounds().top));
}


void
ChatTabView::RestoreScroll(int32 topOffset, bool atBottom)
{
	// LoadSession already left it at the end. -1 = no saved position;
	// 0 is a real one (scrolled to the very top).
	if (atBottom || topOffset < 0) return;
	fPendingTopOffset = topOffset;
	// Deferred rather than posted: a restored window is built before it is
	// shown, and a plain PostMessage can be handled before the first layout
	// has given the text its real width. A short one-shot timer lands after.
	BMessage apply(gui::MSG_APPLY_SCROLL);
	BMessageRunner::StartSending(BMessenger(this), &apply, 150000LL, 1);
}


void
ChatTabView::FocusInput()
{
	if (fInput) fInput->MakeFocus(true);
}


size_t
ChatTabView::PromptHistoryCount() const
{
	return fInput ? fInput->HistoryCount() : 0;
}


void
ChatTabView::ClearPromptHistory()
{
	if (fInput) fInput->ClearHistory();
}


void
ChatTabView::SavePromptHistory(const std::string& path)
{
	if (fInput) fInput->SaveHistory(path);
}


void
ChatTabView::LoadPromptHistory(const std::string& path)
{
	if (fInput) fInput->LoadHistory(path);
}


float
ChatTabView::InputPaneWeight() const
{
	return fVSplit ? fVSplit->ItemWeight((int32)1) : 0.0f;
}


void
ChatTabView::SetInputPaneWeight(float weight)
{
	if (!fVSplit) return;
	fVSplit->SetItemWeight((int32)1, weight, false);
	fVSplit->SetItemWeight((int32)0, 1.0f, true);
}


// Re-fit the tab after the window frame changed.
//
// The BSplitView does not always track the window's content width on a live
// resize — it leaves its children (and thus the chat column) frozen at their
// previous width, pushing content off the right edge. Nudging the split's
// layout makes it re-fit its items.
//
// During a live drag the app_server issues a continuous stream of resize
// events but does not always repaint layout-managed children sitting beside a
// manually-resized B_FOLLOW_ALL view (the InputContainer) — the Send/Stop/
// Clear column can be left un-redrawn and appear to vanish. Forcing the input
// bar and each button to repaint every tick keeps them on screen.
void
ChatTabView::OnWindowResized(bool inputMarked)
{
	if (fVSplit) {
		fVSplit->InvalidateLayout(true);
		fVSplit->Relayout();
	}

	if (fInputBar) {
		fInputBar->Invalidate();
		if (fSend)     fSend->Invalidate();
		if (fStop)     fStop->Invalidate();
		if (fClearBtn) fClearBtn->Invalidate();
	}

	if (fInputPane && fInputPane->IsHidden() && inputMarked)
		fInputPane->Show();

	// The TokenBar text is drawn by hand; repaint it so its right-aligned
	// context label re-runs the collision logic at the new width.
	if (fTokenBar)
		fTokenBar->Invalidate();

	// Keep the output text rect in sync with the view bounds so word-wrap
	// and Insert() render correctly after the window is resized.
	if (fOutput) {
		const BRect bounds = fOutput->Bounds();
		fOutput->SetTextRect(bounds.InsetByCopy(4.0f, 4.0f));
	}
	if (fInput && fInput->IsFocus())
		fInput->Invalidate();
}


void
ChatTabView::SetLudicrousBadge(bool on)
{
	if (fTokenBar) fTokenBar->SetLudicrous(on);
}


void
ChatTabView::SetPlanBadge(bool on)
{
	if (fTokenBar) fTokenBar->SetPlan(on);
}


void
ChatTabView::SetRemoteBadge(bool on)
{
	if (fTokenBar) fTokenBar->SetRemote(on);
}


// A remote (Telegram) turn finished. Append the user + assistant messages to
// this tab's history on the window thread so the session stays in sync and
// the exchange is saved, AND render it into the transcript so the tab mirrors
// what the phone saw. This is the Telegram → GUI half of the bidirectional
// mirror (the GUI → Telegram half lives in ChatSession::_Spawn).
void
ChatTabView::AppendRemoteTurn(const BMessage* msg)
{
	if (msg == nullptr || !fSession) return;

	const char* userStr = nullptr;
	const char* asstStr = nullptr;
	if (msg->FindString("user", &userStr) != B_OK
	    || msg->FindString("assistant", &asstStr) != B_OK)
		return;

	try {
		nlohmann::json userMsg = nlohmann::json::parse(userStr);
		nlohmann::json asstMsg = nlohmann::json::parse(asstStr);

		// Pull plain text out of each message for display. Content may be a
		// string or an array of typed blocks; we render the text blocks and
		// ignore images/tool_use for the transcript.
		const std::string userText =
			PlainTextFromContent(userMsg.value("content", nlohmann::json{}));
		const std::string asstText =
			PlainTextFromContent(asstMsg.value("content", nlohmann::json{}));

		{
			std::lock_guard<std::mutex> lock(fSession->MessagesMutex());
			fSession->Messages().push_back(std::move(userMsg));
			fSession->Messages().push_back(std::move(asstMsg));
		}
		_RequestSessionSave();

		// Render the exchange. The user label says where the turn came
		// from: a dim 📡 for Telegram, or 🤝 and the colleague's name for
		// an Ask from another team member.
		_DismissWelcome();
		const char* from = nullptr;
		std::string userLabel = "\n\xF0\x9F\x93\xA1 you \xE2\x96\xB8 ";
		if (msg->FindString("from", &from) == B_OK && from && from[0])
			userLabel = std::string("\n\xF0\x9F\xA4\x9D ") + from + " \xE2\x96\xB8 ";
		AppendWithColor(fOutput, userLabel, kColorUserLabel, fZoomFactor);
		_AppendText(userText + "\n");
		AppendWithColor(fOutput, _AssistantLabel(),
			kColorModelLabel, fZoomFactor);
		if (!asstText.empty()) _AppendText(asstText + "\n");
		// Turn count and tree row (title, turns) follow.
		_NotifyWindowStateChanged();
	} catch (const std::exception& e) {
		config::LogLine(std::string("remote append parse failed: ") + e.what());
	}
}
