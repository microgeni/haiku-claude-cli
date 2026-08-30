// chat_tab_view.cpp — the contents of one tab: transcript, spinner row,
// token bar and input pane.
//
// Extracted from chat_window.cpp (phase 1b of docs/TABS_PLAN.md). This step
// moves the widgets and the layout; the streaming handlers still live in
// ChatWindow and are moved in the following step, at which point the
// session's sink is retargeted from the window to this view.

#include "chat_tab_view.h"

#include <algorithm>

#include <Alert.h>
#include <Bitmap.h>
#include <ControlLook.h>
#include <LayoutBuilder.h>
#include <Message.h>
#include <MessageFilter.h>
#include <Looper.h>
#include <Screen.h>
#include <SplitView.h>
#include <String.h>

#include "api.h"
#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "gui_widgets.h"

using gui::ScalePx;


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
}


// True while a turn is streaming. The window consults this before closing
// the tab or the window.
bool
ChatTabView::IsBusy() const
{
	return fSession && fSession->IsBusy();
}


std::string
ChatTabView::TabLabel() const
{
	return fSession ? fSession->Label() : std::string("Session");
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


void
ChatTabView::AttachedToWindow()
{
	BView::AttachedToWindow();
	// Phase 1b step 2: once the streaming handlers live here, this is where
	// the session's sink target becomes BMessenger(this) so a background tab
	// keeps streaming into its own transcript.
}


// The streaming and per-tab UI messages still arrive at ChatWindow, which
// owns the handlers for now. Anything sent directly to this view falls
// through to BView until step 2 moves those cases here.
void
ChatTabView::MessageReceived(BMessage* msg)
{
	BView::MessageReceived(msg);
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
