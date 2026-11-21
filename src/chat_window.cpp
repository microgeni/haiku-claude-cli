// chat_window.cpp — Claude GUI main window implementation.
//
// Three native widget classes are defined here before ChatWindow:
//   InputView    — multi-line input with history, placeholder, Shift+Enter.
//   TokenBar     — thin coloured fill bar showing context usage.
//   SettingsDialog — dialog window for system prompt / model config.
//   SpinnerView  — animated thinking indicator.
//
// All view mutations happen on the main thread inside MessageReceived or
// layout callbacks. The worker thread communicates exclusively via BMessages.

#include "chat_window.h"

#include "board_window.h"
#include "subagent.h"

// GTab is only used as a parameter type in the OnTab* overrides, for which
// the forward declaration in GTabView.h suffices. Including GTab.h here would
// pull in TabButtons.h/Draggable.h and their unused-parameter warnings.
// Vendored (Genio/WP2). Their inline default hooks and drop-zone stubs have
// unused parameters, which this project's -Wextra build flags. We keep local
// patches to src/gtab/ to a documented minimum (see src/gtab/README.md), so
// silence it at the include rather than editing vendored code again.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "gtab/GTab.h"
#include "gtab/TabsContainer.h"
#pragma GCC diagnostic pop
#include <CardLayout.h>
#include <Clipboard.h>
#include <CardView.h>
#include <Screen.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <set>
#include <string>

#include <Alert.h>
#include <AppFileInfo.h>
#include <Application.h>
#include <Bitmap.h>
#include <CheckBox.h>
#include <ControlLook.h>
#include <File.h>
#include <Font.h>
#include <GroupLayout.h>
#include <GroupView.h>
#include <Box.h>
#include <IconUtils.h>
#include <LayoutBuilder.h>
#include <LayoutUtils.h>
#include <Menu.h>
#include <MenuBar.h>
#include <Message.h>
#include <MessageFilter.h>
#include <MessageRunner.h>
#include <Notification.h>
#include <OS.h>
#include <Roster.h>
#include <ScrollBar.h>
#include <ScrollView.h>
#include <SeparatorView.h>
#include <Slider.h>
#include <SplitView.h>
#include <SpaceLayoutItem.h>
#include <TextView.h>
#include <Window.h>

#include <FilePanel.h>
#include <ListItem.h>
#include <MenuItem.h>
#include <NodeInfo.h>
#include <Path.h>
#include <SplitView.h>
#include <PopUpMenu.h>

#include <private/interface/AboutWindow.h>
#include "agents.h"
#include "api.h"
#include "code_styler.h"
#include "syntax_highlight.h"
#include "config.h"
#include "gui_sink.h"
#include "tee_sink.h"
#include "md_renderer.h"
#include "models.h"
#include "learn.h"
#include "skills.h"
#include "tools.h"
#include "paths.h"
#include "session_store.h"
#include "team.h"
#include "telegram.h"
#include "transcript_export.h"
#include "gui_widgets.h"
#include "app_identity.h"
#include "gui_prefs.h"
#include "gui_scale.h"
#include "avatar.h"
#include "project_tree.h"
#include "gui_colors.h"
#include "diagnostics.h"
#include "image_util.h"

// ---------------------------------------------------------------------------
// Colour helpers — prefer ui_color() for theme-aware values.
// Hard-coded values are used only for chat-content colours that intentionally
// stay dark regardless of the system theme (the output area is always dark).
// ---------------------------------------------------------------------------
namespace {

// The Settings "Working directory" field shows the directory the
// conversation actually uses, so an inherited one is visible rather than
// blank. These two functions are the translation between that display and
// the stored value, and must stay a matched pair.
//
// A session's working directory is an *override*: empty means "follow the
// project root" (ChatSession::EffectiveWorkingDir). So the field is filled
// from the project root when there is no override, and any text naming the
// project root is stored back as empty. Without that second half, merely
// opening and closing Settings would turn a following tab into one pinned
// at today's project path.
//
// The store half of this pair is gone with the editable field: Settings
// shows the working directory as a label now, so nothing writes a
// per-session override back and there is nothing to normalise.

std::string
working_dir_for_display(const std::string& override_dir,
                        const std::string& projectDir)
{
	return override_dir.empty() ? projectDir : override_dir;
}

// HiDPI scaling helpers moved to gui_scale.{h,cpp} (shared with the
// extracted widget/dialog units). Thin file-local aliases keep the many
// unqualified gui_scale()/ScalePx() call sites in this file unchanged.
float gui_scale() { return gui::Scale(); }
float ScalePx(float px) { return gui::ScalePx(px); }

// ChoiceModal, RenameModal, and NotifySlider
// moved to gui_widgets.{h,cpp} — self-contained helper widgets that talk to
// the window only via gui::MSG_* codes. Included through chat_window.h.

// The chat output palette (kColor*) moved to gui_colors.h so the extracted
// view classes share the exact same constants. Included at the top of this
// file; the names are unchanged.

// Known Anthropic models listed in the model picker.
// Fallback model list shown in the picker until the live /v1/models fetch
// replaces it. Kept roughly current with the API lineup; the background
// fetch in _PopulateModelMenu() is the source of truth at runtime.
const char* kKnownModels[] = {
	"claude-opus-4-8",
	"claude-opus-4-7",
	"claude-opus-4-6",
	"claude-opus-4-5",
	"claude-sonnet-5",
	"claude-sonnet-4-6",
	"claude-sonnet-4-5",
	"claude-haiku-4-5",
	"claude-opus-4-1",
	"claude-3-7-sonnet-20250219",
	"claude-3-5-sonnet-20241022",
	"claude-3-5-haiku-20241022",
	nullptr
};

} // namespace


// ===========================================================================
// InputView, InputContainer, ChatTextView, TokenBar, and WelcomeView moved to
// gui_views.{h,cpp} — custom views decoupled from ChatWindow (they talk to the
// window only via gui::MSG_* codes). Declarations included through
// chat_window.h.
// ===========================================================================


// ===========================================================================
// SettingsDialog moved to settings_dialog.{h,cpp} — a standalone dialog
// window coupled to its owner only via gui::MSG_* codes and a BWindow*
// parent. Included through chat_window.h.


// The spinner vocabulary and AppendWithColor moved to chat_tab_view.cpp
// along with the transcript rendering that used them.



// ===========================================================================
// ChatWindow
// ===========================================================================

// ---------------------------------------------------------------------------
// ClaudeTabView — auto-hiding tab strip.
// ---------------------------------------------------------------------------

// Posted by ClaudeTabView to itself; see _UpdateTabBarVisibility.
static constexpr uint32 kRefreshTabStrip = 'RfTS';


// ---------------------------------------------------------------------------
// ClaudeTab — one tab in the strip. A GTabCloseButton that can also carry a
// person's face: when the conversation behind it is a team member, the tab
// leads with their avatar (picture, else initials in the role colour), the
// same face the tree shows, so the two are recognisably the same person.
// File-local: only CreateTabView makes one and only RefreshTabLabels
// talks to it, and keeping gtab/GTab.h out of chat_window.h keeps that
// vendored header's warnings out of every other translation unit.
// ---------------------------------------------------------------------------

// The "waiting on you" badge: a small amber dot drawn at a tab's leading
// edge. Amber rather than red — the session is stalled on a question, not
// in error. Scaled with the rest of the UI so it holds up on HiDPI.
static const float    kBadgeDiameter = gui::ScalePx(8);
static const float    kBadgeGap      = gui::ScalePx(4);
static const rgb_color kAttentionColor = { 255, 176, 0, 255 };
// The activity dot's green, and its clock. One shared phase for every
// window's strip: the dots breathing in step reads as one app working,
// and the phase is cosmetic state nobody ever reads back.
static const rgb_color kColorBusyDot = { 76, 175, 80, 255 };
static const int32     kPulseSteps   = 12;
static int32           sTabPulsePhase = 0;
// Tick period. Slow enough to be a breath rather than a blink, fast
// enough that a dot appearing mid-cycle still moves within the second.
static const bigtime_t kPulseInterval = 120000;   // µs
static const uint32    kMsgTabPulse   = 'TbPl';


class ClaudeTab : public GTabCloseButton {
public:
	ClaudeTab(const char* label, const BHandler* handler);
	~ClaudeTab() override;

	// Set (or, with an empty person, clear) the face. `sessionPath` lets
	// a chosen picture be loaded; the colour is the role's, if any.
	void SetAvatar(const std::string& person, const std::string& sessionPath,
	               const rgb_color* roleColor);

	// "Waiting on you" — this tab's turn is parked on an unanswered
	// permission or choice prompt (docs/TABS_PLAN.md §13.4a). A steady
	// badge, not a flash: the state persists until the prompt is answered,
	// so the indicator must too.
	void SetAttention(bool waiting);

	// Unread board messages from this tab's person. Bolds the label and
	// is counted in the sidebar row for the same person — one signal,
	// wherever that person appears.
	void SetUnread(int n);

	// A turn is running in this tab. Shown as the leading dot, breathing
	// (ClaudeTabView ticks the shared phase); an idle tab shows no dot at
	// all. This slot used to show a steady dot for unread, which put a
	// circle on every team tab all day and said nothing about NOW —
	// activity is what a glance at the strip actually asks about.
	void SetBusy(bool busy);

	// Mark this as the board's tab: a kanban glyph takes the slot a
	// person's face would use, so the board is picked out of the strip the
	// same way a person is, rather than being the one unlabelled-looking
	// tab among faces.
	// Mark this as one of the project's VIEW tabs: the matching glyph takes
	// the slot a person's face would use, so a view is picked out of the
	// strip the same way a person is, rather than being an unlabelled-
	// looking tab among faces. The marks are the sidebar's own
	// (gui_widgets.h, namespace glyph), so a row and the tab it opens read
	// as one thing.
	//
	// Applied on every RefreshTabLabels pass, derived from the content
	// view, rather than set once when the tab is made: set-once lost the
	// mark whenever the strip rebuilt a tab, which reordering does.
	enum ViewKind { kNotAView, kBoardView, kActivityView, kReportsView,
	                kScheduleView, kDocsView, kUsageView };
	void SetViewGlyph(ViewKind kind);

	BSize MaxSize() override;
	void  DrawContents(BView* owner, BRect frame, const BRect& updateRect,
	                   bool isFront) override;
	// Right-click opens the strip's context menu. Handled here rather than
	// in TabsContainer::MouseDownOnTab — which has the empty secondary
	// branch that would be the obvious home — because that is vendored
	// code (src/gtab/README.md: prefer upstream over a local patch), and
	// ClaudeTabView already supplies its own tab class through the virtual
	// CreateTabView. So this needs no patch at all.
	void  MouseDown(BPoint where) override;

private:
	float _AvatarWidth() const;
	float _BadgeWidth() const;
	// The kanban glyph, drawn rather than shipped as an icon for the same
	// reason the faces are: it has to stay crisp at whatever height the
	// tab strip happens to be.
	// The mark for whichever view this tab holds, shared with the sidebar
	// row that opens it (gui_widgets.h, namespace glyph).
	static void _DrawViewGlyph(BView* owner, BRect rect, ViewKind kind);

	std::string fPerson;
	std::string fSessionPath;
	rgb_color   fColor;
	bool        fHasColor = false;
	bool        fWaiting  = false;
	bool        fBusy     = false;
	ViewKind    fViewKind = kNotAView;
	int         fUnread   = 0;
	BBitmap*    fPicture  = nullptr;   // owned; null = initials
};

ClaudeTab::ClaudeTab(const char* label, const BHandler* handler)
	:
	GTabCloseButton(label, handler)
{
}


ClaudeTab::~ClaudeTab()
{
	delete fPicture;
}


// The tab strip's context menu.
//
// "Close Inactive Tabs" appears only when there is more than one tab,
// because at one tab it is the one command that could not do anything:
// there are no inactive tabs to close, and an item permanently greyed out
// is worse than an item that is simply not there.
//
// Nothing destructive happens inline. BPopUpMenu::Go() is synchronous and
// runs its own event loop, so acting on the choice here would destroy views
// from inside a MouseDown on one of them; the choice is posted to
// ClaudeTabView instead and carried out once this returns.
void
ClaudeTab::MouseDown(BPoint where)
{
	BMessage* const msg = Window() != nullptr ? Window()->CurrentMessage()
	                                          : nullptr;
	const int32 buttons = msg != nullptr ? msg->GetInt32("buttons", 0) : 0;
	if ((buttons & B_SECONDARY_MOUSE_BUTTON) == 0) {
		GTabCloseButton::MouseDown(where);
		return;
	}

	TabsContainer* const container = Container();
	if (container == nullptr) return;
	const int32 index = container->IndexOfTab(this);
	if (index < 0) return;
	ClaudeTabView* const tabView =
		dynamic_cast<ClaudeTabView*>(container->GetGTabView());

	BPopUpMenu* menu = new BPopUpMenu("tabcontext", false, false);
	menu->AddItem(new BMenuItem("Close Tab",
		new BMessage(gui::MSG_TAB_CLOSE_AT)));
	// Offered only when it would close something. That means at least one
	// inactive CONVERSATION — view tabs do not count, because they are not
	// closed — and only from a conversation's own tab: "inactive" is
	// relative to an active conversation, and right-clicking the board
	// would otherwise offer to close every chat in the window at once.
	if (tabView != nullptr && tabView->IsConversationTab(this)
	    && tabView->CountInactiveConversations(this) > 0) {
		menu->AddItem(new BMenuItem("Close Inactive Tabs",
			new BMessage(gui::MSG_TAB_CLOSE_INACTIVE)));
	}

	BMenuItem* const chosen = menu->Go(ConvertToScreen(where), false, true);
	if (chosen != nullptr && chosen->Message() != nullptr) {
		BMessage out(chosen->Message()->what);
		// The clicked tab, not the front one: a right-click does not
		// select, so the two are routinely different.
		out.AddInt32("index", index);
		BMessenger(container->GetGTabView()).SendMessage(&out);
	}
	delete menu;
}


void
ClaudeTab::SetAvatar(const std::string& person, const std::string& sessionPath,
                     const rgb_color* roleColor)
{
	fPerson      = person;
	fSessionPath = sessionPath;
	fHasColor    = roleColor != nullptr;
	if (fHasColor) fColor = *roleColor;
	else           fColor = ui_color(B_CONTROL_HIGHLIGHT_COLOR);

	// The strip draws initials on a disc in the role colour, never the
	// person's picture: a tab is a few pixels tall and two letters in a
	// known colour survive that, where a scaled-down photo does not. The
	// picture belongs to the identity bar, which has room for it. fPicture
	// stays null and DrawContents falls through to avatar::DrawInitials.
	//
	// Kept (rather than deleted) as a field so an already-loaded picture
	// from a previous build of this tab is released rather than leaked.
	delete fPicture;
	fPicture = nullptr;
	Invalidate();
}


float
ClaudeTab::_AvatarWidth() const
{
	// Face plus its gap, or nothing: a plain conversation's tab is
	// unchanged. The board's glyph uses the same slot, so it measures the
	// same — otherwise the label would be drawn over the top of it.
	return (fPerson.empty() && fViewKind == kNotAView)
		? 0.0f : Bounds().Height() - 4.0f + 4.0f;
}


void
ClaudeTab::SetViewGlyph(ViewKind kind)
{
	if (kind == fViewKind) return;
	fViewKind = kind;
	// Takes width like a face does, so the strip must re-measure rather
	// than merely repaint.
	InvalidateLayout();
	Invalidate();
}


// The mark for whichever view this tab holds, shared with the sidebar row
// that opens it (gui_widgets.h, namespace glyph) so the two read as one
// thing. No default case: a kind added later must be given a mark here
// rather than quietly inheriting the board's.
void
ClaudeTab::_DrawViewGlyph(BView* owner, BRect rect, ViewKind kind)
{
	switch (kind) {
		case kBoardView:    glyph::DrawBoard(owner, rect);    break;
		case kActivityView: glyph::DrawActivity(owner, rect); break;
		case kReportsView:  glyph::DrawReports(owner, rect);  break;
		case kScheduleView: glyph::DrawSchedule(owner, rect); break;
		case kDocsView:     glyph::DrawDocs(owner, rect);     break;
		case kUsageView:    glyph::DrawUsage(owner, rect);    break;
		case kNotAView:                                       break;
	}
}


void
ClaudeTab::SetAttention(bool waiting)
{
	if (waiting == fWaiting) return;   // repainted on every turn; stay cheap
	fWaiting = waiting;
	// The badge takes width, so the strip has to re-measure, not just
	// repaint: MaxSize() is what the container lays the tabs out from.
	InvalidateLayout();
	Invalidate();
}


void
ClaudeTab::SetUnread(int n)
{
	if (n == fUnread) return;          // repainted on every turn; stay cheap
	fUnread = n;
	// Unread only bolds the label now — the leading dot belongs to
	// activity (SetBusy) — so no width is reserved or released here.
	Invalidate();
}


void
ClaudeTab::SetBusy(bool busy)
{
	if (busy == fBusy) return;
	fBusy = busy;
	// The dot takes width, so the strip re-measures when it appears or
	// vanishes; while it breathes, the reserved slot is constant and only
	// repaints (see DrawContents).
	InvalidateLayout();
	Invalidate();
}


float
ClaudeTab::_BadgeWidth() const
{
	// Reserved for either indicator: they share the leading slot, so the
	// tab is the same width whichever one is showing.
	return (fWaiting || fBusy) ? kBadgeDiameter + kBadgeGap : 0.0f;
}


BSize
ClaudeTab::MaxSize()
{
	BSize size = GTabCloseButton::MaxSize();
	size.width += _AvatarWidth() + _BadgeWidth();
	return size;
}


void
ClaudeTab::DrawContents(BView* owner, BRect frame, const BRect& updateRect,
                        bool isFront)
{
	// The badge sits at the leading edge, before the face, so it lands in
	// the same place on every tab and can be scanned down the strip.
	// Waiting wins the slot when both apply: being stalled on a question
	// is the more urgent signal, and a stalled turn is not doing anything
	// worth animating anyway.
	//
	// The activity dot BREATHES: its diameter swings with the shared
	// phase (sTabPulsePhase, ticked by ClaudeTabView while any tab is
	// busy), centred in a fixed slot so the label never wobbles. An idle
	// tab draws nothing here.
	if (!fWaiting && fBusy) {
		const float phase =
			static_cast<float>(sTabPulsePhase % kPulseSteps) / kPulseSteps;
		const float swing = 0.5f * (1.0f + sinf(phase * 2.0f * (float)M_PI));
		const float d     = kBadgeDiameter * (0.60f + 0.40f * swing);
		const float top   = frame.top + (frame.Height() - d) / 2.0f;
		const float left  = frame.left + kBadgeGap
		                  + (kBadgeDiameter - d) / 2.0f;
		const BRect dot(left, top, left + d, top + d);
		owner->PushState();
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->SetHighColor(kColorBusyDot);
		owner->FillEllipse(dot);
		owner->PopState();
		frame.left += kBadgeGap + kBadgeDiameter;
	}
	if (fWaiting) {
		const float d   = kBadgeDiameter;
		const float top = frame.top + (frame.Height() - d) / 2.0f;
		const BRect dot(frame.left + kBadgeGap, top,
		                frame.left + kBadgeGap + d, top + d);

		owner->PushState();
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->SetHighColor(kAttentionColor);
		owner->FillEllipse(dot);
		owner->PopState();

		frame.left = dot.right + kBadgeGap;
	}

	// Bold while unread, the same rule the sidebar row uses. The base
	// class draws the label with the owner's current font, so swapping it
	// here is all that is needed.
	BFont previous;
	owner->GetFont(&previous);
	if (fUnread > 0) {
		BFont bold(be_bold_font);
		bold.SetSize(previous.Size());
		owner->SetFont(&bold);
	}

	if (fPerson.empty() && fViewKind == kNotAView) {
		GTabCloseButton::DrawContents(owner, frame, updateRect, isFront);
		if (fUnread > 0) owner->SetFont(&previous);
		return;
	}
	// Face (or the board's glyph) on the left, inset a couple of pixels
	// from the tab's top and bottom, then the label and close button in
	// what remains.
	const float side = frame.Height() - 6.0f;
	const BRect face(frame.left + 6.0f, frame.top + 3.0f,
	                 frame.left + 6.0f + side, frame.top + 3.0f + side);
	if (fViewKind != kNotAView) {
		_DrawViewGlyph(owner, face, fViewKind);
	} else if (fPicture != nullptr) {
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->DrawBitmap(fPicture, fPicture->Bounds(), face,
		                  B_FILTER_BITMAP_BILINEAR);
	} else {
		avatar::DrawInitials(owner, face, fPerson, fColor);
	}
	owner->SetDrawingMode(B_OP_COPY);

	BRect rest = frame;
	rest.left = face.right + 4.0f;
	GTabCloseButton::DrawContents(owner, rest, updateRect, isFront);
	if (fUnread > 0) owner->SetFont(&previous);
}


// ---------------------------------------------------------------------------
// ClaudeTabView
// ---------------------------------------------------------------------------

GTab*
ClaudeTabView::CreateTabView(const char* label)
{
	return new ClaudeTab(label, this);
}


ClaudeTabView::ClaudeTabView(const char* name, BWindow* owner)
	:
	// Unique-per-window affinity (the window pointer) so tabs cannot yet be
	// dragged between windows; within a window, reordering works. Shared
	// affinity + an async handoff is phase 6 (docs/TABS_PLAN.md §7.2).
	GTabView(name, (tab_affinity)(addr_t)owner, B_VERTICAL,
	         B_WIDTH_FROM_LABEL, true /* closeButton */, true /* menuButton */)
{
	// Start hidden: a fresh window has exactly one tab.
	SetTabBarVisible(false);
}


void
ClaudeTabView::SetAlwaysShowTabBar(bool on)
{
	if (fAlwaysShowTabBar == on) return;
	fAlwaysShowTabBar = on;
	_UpdateTabBarVisibility();
}


// Record the tab -> view association here: OnTabRemoved is handed only the
// GTab, and by then GTabView has already detached the view, so there is no
// way to recover it later.
void
ClaudeTabView::OnTabAdded(GTab* tab, BView* view)
{
	if (ChatTabView* chatTab = dynamic_cast<ChatTabView*>(view))
		fTabViews[tab] = chatTab;
	// Every tab, whatever it holds — see fTabContent.
	if (tab != nullptr && view != nullptr)
		fTabContent[tab] = view;
	_UpdateTabBarVisibility();

	// Re-derive labels and glyphs for the whole strip.
	//
	// This is what keeps a VIEW tab's icon through a reorder. Dragging a
	// tab does not move it: GTabView::MoveTabs removes it, builds a fresh
	// one from its label alone (CreateTabView(GTab*)) and adds that, so the
	// new tab carries no glyph. For a conversation the glyph came back
	// anyway, because OnTabSelected posts MSG_TAB_STATE and
	// _SyncChromeToSession rebuilds it — but that function returns early
	// when _Session() is null, which is exactly the case for a view tab.
	// So the view's own mark was the one thing a reorder lost.
	//
	// Posted, not called: we are inside GTabView::AddTab, and relabelling
	// mid-add triggers layout on a strip that is not finished changing.
	if (Looper() != nullptr)
		Looper()->PostMessage(kRefreshTabStrip, this);
}


// "Removed from this strip" is NOT "about to be destroyed", so this hook
// must not shut the session down. GTabView::MoveTabs — plain drag-reorder —
// calls RemoveTab + OnTabRemoved and then re-adds the very same view under
// a fresh GTab (OnTabAdded re-registers it). Joining the worker here used
// to cancel whatever turn that tab had in flight and delete its sink, while
// the view sailed into its new slot looking healthy. The only caller that
// really destroys the view is _CloseTab, which shuts the session down
// itself before DestroyTabAndView; this hook just drops the stale map
// entry and repairs selection and scroll.
void
ClaudeTabView::OnTabRemoved(GTab* tab)
{
	fTabViews.erase(tab);
	fTabContent.erase(tab);
	_UpdateTabBarVisibility();

	// Never leave the card view with nothing showing. GTabView::SelectTab
	// only touches the card when IndexOfTab() is valid, and
	// DestroyTabAndView finishes with SelectTab(Container()->SelectedTab()),
	// which is null whenever the removed tab was not the selected one (or
	// the container has no selection left). The card layout then keeps no
	// visible item: the window shows an empty pane, and FrontTab() — and so
	// _Session() — returns null, which is what made a following _NewTab()
	// misbehave. Re-select explicitly rather than trusting the fallthrough.
	if (CountTabs() > 0 && FrontTab() == nullptr)
		SelectTabAt(0);

	// RemoveTab adjusts the scroll offset with a heuristic that can leave
	// the strip scrolled past the remaining tabs, so re-assert that the
	// selected one is on screen.
	if (CountTabs() > 0)
		EnsureSelectedIsDisplayed();

	// Backstop: a user-initiated close never gets here at one tab (_CloseTab
	// turns it into a window quit with the tab intact), but removals that
	// bypass _CloseTab do exist — MoveTabs empties the container for an
	// instant when the sole tab is dragged onto the Filler or the card view
	// — so should the view ever end up empty, the window still goes with
	// it rather than lingering as an empty pane (docs/TABS_PLAN.md §9.7).
	// Posted rather than called — we are inside GTabView's teardown of this
	// very tab, and quitting the looper underneath it would pull the rug
	// out. Note that on this path the front tab is already gone, so the
	// per-tab prefs cannot be saved; _SaveGuiPrefs carries the previous
	// values forward. Logged because nobody exercises this branch on
	// purpose: a line here is the only sign that an unexpected removal
	// path is in play.
	if (CountTabs() == 0 && Window() != nullptr) {
		std::fprintf(stderr, "tabs: last tab removed outside _CloseTab; "
			"quitting window as backstop\n");
		Window()->PostMessage(B_QUIT_REQUESTED);
	}
}


// Any change of front tab — clicking a tab, Cmd-1..9, closing one, or a new
// tab being selected — must resync the window chrome, which is all derived
// from the front tab's session: title, tab label, plan-mode checkmark,
// View menu state, and the settings dialog's fields. Posted rather than
// called directly because GTabView invokes this during selection changes.
void
ClaudeTabView::OnTabSelected(GTab* /*tab*/)
{
	if (Window() != nullptr)
		Window()->PostMessage(gui::MSG_TAB_STATE);
}


void
ClaudeTabView::SelectTabAt(int32 index)
{
	if (Container() == nullptr) return;
	if (index < 0 || index >= Container()->CountTabs()) return;
	if (GTab* tab = Container()->TabAt(index)) {
		SelectTab(tab);
		// Cmd-1..9 can select a tab that is scrolled out of the strip.
		EnsureSelectedIsDisplayed();
	}
}


void
ClaudeTabView::CloseTabAt(int32 index)
{
	if (Container() == nullptr) return;
	if (index < 0 || index >= Container()->CountTabs()) return;
	if (GTab* tab = Container()->TabAt(index))
		_CloseTab(tab);
}


void
ClaudeTabView::CloseFrontTab()
{
	if (Container() == nullptr) return;
	if (GTab* tab = Container()->SelectedTab())
		_CloseTab(tab);
}


// Closing the last tab closes the window (docs/TABS_PLAN.md §9.7: "Cmd-W —
// close tab, or window at one tab"). It does so the way WebPositive does:
// by posting B_QUIT_REQUESTED with the tab still in place, NOT by tearing
// the tab down and letting the empty window notice. The order matters.
// QuitRequested() persists the zoom factor, model, input-pane weight and
// prompt history — all of which live on the front tab — and a window whose
// only tab has already been destroyed has nothing left to read them from:
// FrontTab() is null once the card view is empty, and _SaveGuiPrefs()
// dereferenced it. Leaving the tab alive means the last-tab close and Cmd-Q
// are one quit path, saving the same things in the same order; the tab's
// worker is joined by QuitRequested's Shutdown loop just as on Cmd-Q.
//
// OnTabRemoved still posts the quit when the count reaches zero, as a
// backstop for removals that bypass this — MoveTabs is one (see there).
//
// The worker MUST be joined before GTabView deletes the view:
// DestroyTabAndView ends in `delete fromView`, and the session dies with
// the view, so a turn still in flight would be streaming into a freed
// handler. It is done here, at the one site that genuinely destroys, and
// not in OnTabRemoved, which MoveTabs also calls for a mere reorder.
void
ClaudeTabView::_CloseTab(GTab* tab)
{
	if (tab == nullptr) return;
	auto it = fTabViews.find(tab);
	ChatTabView* const view = (it != fTabViews.end()) ? it->second : nullptr;

	// A VIEW tab — the board, the feed, the reports, the schedule — is not
	// a conversation, and closing one must never quit the application.
	//
	// The last-tab rule below is right for a conversation: Cmd-W on your
	// last chat closing the window is ordinary behaviour. Applied to a
	// view it meant that toggling Activity off while it was the only tab
	// quit the app outright — from a View menu item, with no prompt, no
	// log line (this path prints nothing) and no debug_server entry (it is
	// an orderly exit), which made it look like a crash and left no
	// evidence anywhere.
	//
	// A view also has no session, so there is nothing to retire and
	// nothing to shut down.
	if (view == nullptr) {
		// Never empty the window: OnTabRemoved's backstop would quit it,
		// which is the very thing being prevented. Leaving the view open
		// is the lesser surprise — the user asked to hide a panel, not to
		// end the session.
		if (CountTabs() <= 1) return;
		DestroyTabAndView(tab);
		return;
	}

	// Refuse while a colleague is answering an Ask in this tab. That turn
	// runs on the ASKER's thread inside this session, so Shutdown() cannot
	// stop it: Cancel() returns early because this session's own worker is
	// not running, and Join() has no thread to join. Destroying the view
	// would then free the ChatSession under a live RunDelegatedTurn() call
	// executing on another thread. Refusing is the only safe answer here —
	// the turn is short, and the tab closes fine a moment later.
	//
	// Retire() makes that check atomic with the claim a worker takes: a
	// plain IsDelegated() test could pass and then lose the race to an Ask
	// claiming the session a microsecond later.
	if (CountTabs() <= 1) {
		// The window's QuitRequested retires every tab, this one included.
		if (Window() != nullptr)
			Window()->PostMessage(B_QUIT_REQUESTED);
		return;
	}
	if (view != nullptr && view->Session() != nullptr
	    && !view->Session()->Retire()) {
		BAlert* busy = new BAlert("Close Tab",
		    "A colleague is using this conversation to answer a request.\n\n"
		    "The tab cannot be closed until they finish.",
		    "OK", nullptr, nullptr,
		    B_WIDTH_AS_USUAL, B_INFO_ALERT);
		busy->Go();
		return;
	}

	if (view != nullptr)
		view->Shutdown();
	DestroyTabAndView(tab);
}


// Close every tab except `keep` — the strip's "Close Inactive Tabs".
//
// The tabs are snapshotted before anything is destroyed: closing one
// mutates the container, so walking it by index while closing would skip
// tabs and eventually run off the end.
//
// A tab whose session a colleague is using cannot be freed — the same
// hazard _CloseTab guards, for the same reason — so those are left open
// and counted, and the user is told once at the end rather than once per
// tab. The window is never quit here: `keep` survives by construction, so
// the count cannot reach zero and _CloseTab's last-tab rule has nothing to
// do.
void
ClaudeTabView::_CloseInactiveTabs(GTab* keep)
{
	if (keep == nullptr || Container() == nullptr) return;

	std::vector<GTab*> doomed;
	for (int32 i = 0; i < Container()->CountTabs(); ++i) {
		GTab* const tab = Container()->TabAt(i);
		if (tab == nullptr || tab == keep) continue;
		// Conversations only. A tab absent from fTabViews is a VIEW — the
		// board, the activity feed, the reports, the schedule — which the
		// map deliberately never holds (OnTabAdded only records a
		// ChatTabView). Those are workspace furniture, not conversations:
		// closing them here would throw away the board because two chats
		// were tidied up, and they cost nothing to leave open.
		if (fTabViews.find(tab) == fTabViews.end()) continue;
		doomed.push_back(tab);
	}

	int busy = 0;
	for (GTab* const tab : doomed) {
		auto it = fTabViews.find(tab);
		ChatTabView* const view = (it != fTabViews.end()) ? it->second : nullptr;
		// Retire() makes the "is anyone using this" test atomic with the
		// claim an Ask takes, so a tab cannot be freed a microsecond after
		// passing the check.
		if (view != nullptr && view->Session() != nullptr
		    && !view->Session()->Retire()) {
			++busy;
			continue;
		}
		if (view != nullptr)
			view->Shutdown();
		DestroyTabAndView(tab);
	}

	if (busy > 0) {
		const std::string text = busy == 1
			? std::string("One conversation is being used by a colleague to "
			              "answer a request, so its tab was left open.")
			: std::to_string(busy) + " conversations are being used by "
			  "colleagues to answer requests, so their tabs were left open.";
		BAlert* alert = new BAlert("Close Inactive Tabs", text.c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
		alert->Go();
	}
}


// Whether `tab` holds a conversation. fTabViews is the authority: it only
// ever records a ChatTabView (OnTabAdded), so a tab missing from it is one
// of the views — the board, the feed, the reports, the schedule.
bool
ClaudeTabView::IsConversationTab(GTab* tab) const
{
	return tab != nullptr && fTabViews.find(tab) != fTabViews.end();
}


int32
ClaudeTabView::CountInactiveConversations(GTab* keep) const
{
	if (Container() == nullptr) return 0;
	int32 n = 0;
	for (int32 i = 0; i < Container()->CountTabs(); ++i) {
		GTab* const tab = Container()->TabAt(i);
		if (tab != nullptr && tab != keep && IsConversationTab(tab)) ++n;
	}
	return n;
}


void
ClaudeTabView::SelectLastTab()
{
	if (Container() != nullptr)
		SelectTabAt(Container()->CountTabs() - 1);
}


// The view whose card is showing. Derived from the BCardView rather than
// cached: a stale front-tab pointer would silently address the wrong
// conversation, which is the same trap _Session() avoids.
ChatTabView*
ClaudeTabView::FrontTab() const
{
	BCardView* const cards = CardView();
	if (cards == nullptr) return nullptr;
	BCardLayout* const layout = cards->CardLayout();
	if (layout == nullptr) return nullptr;
	BLayoutItem* const item = layout->VisibleItem();
	if (item == nullptr) return nullptr;
	return dynamic_cast<ChatTabView*>(item->View());
}


BView*
ClaudeTabView::FrontContent() const
{
	BCardView* const cards = CardView();
	if (cards == nullptr) return nullptr;
	BCardLayout* const layout = cards->CardLayout();
	if (layout == nullptr) return nullptr;
	BLayoutItem* const item = layout->VisibleItem();
	return item != nullptr ? item->View() : nullptr;
}


ChatTabView*
ClaudeTabView::TabAt(int32 index) const
{
	BCardView* const cards = CardView();
	if (cards == nullptr) return nullptr;
	BCardLayout* const layout = cards->CardLayout();
	if (layout == nullptr || index < 0 || index >= layout->CountItems())
		return nullptr;
	BLayoutItem* const item = layout->ItemAt(index);
	return item != nullptr ? dynamic_cast<ChatTabView*>(item->View()) : nullptr;
}


// As TabAt, but without the cast: the content view whatever kind it is.
BView*
ClaudeTabView::ContentAt(int32 index) const
{
	BCardView* const cards = CardView();
	if (cards == nullptr) return nullptr;
	BCardLayout* const layout = cards->CardLayout();
	if (layout == nullptr || index < 0 || index >= layout->CountItems())
		return nullptr;
	BLayoutItem* const item = layout->ItemAt(index);
	return item != nullptr ? item->View() : nullptr;
}


int32
ClaudeTabView::CountTabs() const
{
	return Container() != nullptr ? Container()->CountTabs() : 0;
}


void
ClaudeTabView::SetUnreadByPerson(const std::map<std::string, int>& unread)
{
	fUnreadByPerson = unread;
	RefreshTabLabels();
}


void
ClaudeTabView::RefreshTabLabels(){
	if (Container() == nullptr) return;
	for (int32 i = 0; i < Container()->CountTabs(); ++i) {
		GTab* const tab = Container()->TabAt(i);
		if (tab == nullptr) continue;
		// Each tab is labelled from the view it actually owns, so a tab can
		// never end up wearing another conversation's name.
		auto it = fTabViews.find(tab);
		if (it == fTabViews.end() || it->second == nullptr) {
			// Not a conversation: one of the project's views. These used to
			// be skipped entirely, which left their glyph to whatever set
			// it once at creation — and so lost it the moment the strip
			// rebuilt the tab, which reordering does. Deriving it here, on
			// the strip's own pass, means a view tab cannot lose its mark.
			if (ClaudeTab* ct = dynamic_cast<ClaudeTab*>(tab)) {
				const auto found = fTabContent.find(tab);
				BView* const content =
					found != fTabContent.end() ? found->second : nullptr;
				ClaudeTab::ViewKind kind = ClaudeTab::kNotAView;
				std::string label;
				if (dynamic_cast<board_ui::BoardView*>(content) != nullptr) {
					kind  = ClaudeTab::kBoardView;
					label = "Board";
				} else if (activity_ui::ActivityView* a =
						dynamic_cast<activity_ui::ActivityView*>(content)) {
					kind  = ClaudeTab::kActivityView;
					label = a->TabLabel();
				} else if (reports_ui::ReportsView* r =
						dynamic_cast<reports_ui::ReportsView*>(content)) {
					kind  = ClaudeTab::kReportsView;
					label = r->TabLabel();
				} else if (schedule_ui::ScheduleView* s =
						dynamic_cast<schedule_ui::ScheduleView*>(content)) {
					kind  = ClaudeTab::kScheduleView;
					label = s->TabLabel();
				} else if (docs_ui::DocsView* d =
						dynamic_cast<docs_ui::DocsView*>(content)) {
					kind  = ClaudeTab::kDocsView;
					label = d->TabLabel();
				} else if (usage_ui::UsageView* u =
						dynamic_cast<usage_ui::UsageView*>(content)) {
					kind  = ClaudeTab::kUsageView;
					label = u->TabLabel();
				}
				ct->SetViewGlyph(kind);
				if (!label.empty()
				    && label != std::string(tab->Label().String()))
					tab->SetLabel(label.c_str());
			}
			continue;
		}
		const std::string label = it->second->TabLabel();
		if (label != std::string(tab->Label().String()))
			tab->SetLabel(label.c_str());

		// The face travels with the label: person, their file (for a
		// chosen picture) and the role's colour (for initials).
		if (ClaudeTab* ct = dynamic_cast<ClaudeTab*>(tab)) {
			const ChatSession* s = it->second->Session();

			// Attention first, and unconditionally: a plain conversation
			// with no person still has to be able to say it is waiting.
			// Setting it inside the person branch below would skip exactly
			// those tabs, because that branch bails out early.
			ct->SetAttention(s != nullptr && s->IsAwaitingInput());

			// Unread is a property of the PERSON, counted from the board
			// in _RefreshSessionList; the tab just mirrors what the
			// sidebar row for the same person shows.
			int unread = 0;
			if (s != nullptr && !s->Person().empty()) {
				const auto found = fUnreadByPerson.find(s->Person());
				if (found != fUnreadByPerson.end()) unread = found->second;
			}
			ct->SetUnread(unread);

			if (s == nullptr || s->Person().empty()) {
				ct->SetAvatar(std::string(), std::string(), nullptr);
				continue;
			}
			rgb_color color;
			bool hasColor = false;
			// The session's own registry, not the window's: a tab knows
			// its project, and this keeps the face right even mid-move
			// between windows.
			if (const agents::Agent* a = s->Agents()->Find(s->Role()))
				hasColor = avatar::ParseColor(a->color, color);
			ct->SetAvatar(s->Person(), s->SessionPath(),
			              hasColor ? &color : nullptr);
		}
	}
	UpdateBusyTabs();
}


// Mark each conversation tab busy or idle, and keep the breathing tick
// alive exactly as long as something breathes. State is re-derived from
// the sessions on every call — including every tick — so the dot cannot
// outlive its turn: the worst case is one beat of lag, not a dot stuck
// on an idle tab.
void
ClaudeTabView::UpdateBusyTabs()
{
	bool anyBusy = false;
	// The tree's breathing dots ride this same beat: every pass tells
	// the window which conversations are busy, and the window hands the
	// set to the sidebar. One heartbeat, two surfaces, no second timer.
	BMessage busyNote(gui::MSG_BUSY_SESSIONS);
	for (const auto& [tab, view] : fTabViews) {
		ClaudeTab* const ct = dynamic_cast<ClaudeTab*>(tab);
		if (ct == nullptr) continue;
		const bool busy = view != nullptr && view->Session() != nullptr
		                  && view->Session()->IsBusy();
		ct->SetBusy(busy);
		// The breathing is a repaint per beat of the TAB ITSELF: a tab
		// is a view of its own, and invalidating the container repaints
		// only the container — children are clipped out of a parent's
		// invalid region, which left the dot visibly frozen mid-breath.
		if (busy) ct->Invalidate();
		anyBusy = anyBusy || busy;
		if (busy && !view->Session()->SessionPath().empty())
			busyNote.AddString("path",
			                   view->Session()->SessionPath().c_str());
	}
	if (Window() != nullptr) Window()->PostMessage(&busyNote);

	if (anyBusy && fPulseRunner == nullptr && Window() != nullptr) {
		BMessage tick(kMsgTabPulse);
		fPulseRunner = std::make_unique<BMessageRunner>(
			BMessenger(this), &tick, kPulseInterval);
	} else if (!anyBusy && fPulseRunner != nullptr) {
		fPulseRunner.reset();
	}
}


// The tab count is already correct in both hooks: GTabView calls
// Container()->RemoveTab() before OnTabRemoved(), and OnTabAdded() after
// AddTab(), so there is no off-by-one to compensate for.
// See the header: for tabs RefreshTabLabels deliberately does not touch.
void
ClaudeTabView::SetTabLabelAt(int32 index, const char* label)
{
	if (Container() == nullptr || label == nullptr) return;
	GTab* const tab = Container()->TabAt(index);
	if (tab == nullptr) return;
	if (std::string(label) != std::string(tab->Label().String()))
		tab->SetLabel(label);
}


void
ClaudeTabView::_UpdateTabBarVisibility()
{
	const int32 count = Container() != nullptr ? Container()->CountTabs() : 0;
	const bool wasVisible = IsTabBarVisible();
	const bool visible    = fAlwaysShowTabBar || count > 1;
	SetTabBarVisible(visible);

	if (!visible || wasVisible || Container() == nullptr)
		return;

	// The strip has just gone from hidden to shown, which is exactly the
	// second-tab case: opening a tab while only one was open.
	//
	// TabsContainer::AddTab runs ShiftTabs() from inside GTabView::AddTab —
	// BEFORE this hook — so the tab positions were computed while the strip
	// was still hidden and therefore zero-width. Making it visible does not
	// recompute them, so the tabs stay where a zero-width strip put them and
	// the bar draws as an empty, unlabelled band.
	//
	// Relayout so the container will get its real width...
	Container()->InvalidateLayout(true);
	Container()->Relayout();

	// ...but refresh the shift state on the NEXT pass through the looper,
	// not now. Relayout() only marks the layout; the frames are not final
	// until the layout pass actually runs, so calling ShiftTabs() here
	// re-decides tab visibility against widths that are still stale and
	// leaves the newly added tab Hide()den — a correctly labelled,
	// correctly positioned tab that never draws.
	if (Looper() != nullptr)
		Looper()->PostMessage(kRefreshTabStrip, this);
}


void
ClaudeTabView::MessageReceived(BMessage* msg)
{
	if (msg->what == kMsgTabPulse) {
		++sTabPulsePhase;
		// UpdateBusyTabs invalidates each busy TAB — the drawing views
		// themselves. (A container-level Invalidate repainted only the
		// container: children are clipped out of a parent's invalid
		// region, so the dot sat frozen mid-breath.)
		UpdateBusyTabs();
		return;
	}
	if (msg->what == kRefreshTabStrip) {
		// Labels and glyphs first: a tab added or moved needs its mark
		// back regardless of whether the strip's visibility changed.
		RefreshTabLabels();
		if (Container() != nullptr) {
			// A tab added while the strip was hidden is itself left hidden,
			// and nothing ever shows it again: ShiftTabs(0) looks like the
			// remedy but cannot be, because it only iterates indices below
			// the scroll offset —
			//
			//     int32 max = std::max(newShift, fTabShift);
			//     for (int32 i = 0; i < max; i++) ...
			//
			// so with delta 0 and no scrolling (max == 0) the loop never
			// runs. The result is a tab with the right label and the right
			// frame that simply never draws.
			//
			// Show every tab first, then let ShiftTabs re-hide the ones
			// genuinely scrolled out of the strip.
			for (int32 i = 0; i < Container()->CountTabs(); ++i) {
				GTab* const tab = Container()->TabAt(i);
				if (tab != nullptr && tab->IsHidden())
					tab->Show();
			}
			Container()->ShiftTabs(0, "tab bar shown");
			EnsureSelectedIsDisplayed();
		}
		return;
	}
	// A tab's own close button. GTabView would call DestroyTabAndView
	// directly; route it through _CloseTab so the last-tab rule applies to
	// the button as well as to Cmd-W. (Reachable at one tab only with
	// "always show tab bar" on — the bar is hidden otherwise.)
	if (msg->what == GTabCloseButton::kTVCloseTab) {
		const int32 index = msg->GetInt32("index", -1);
		CloseTabAt(index);
		return;
	}
	// The tab strip's context menu (ClaudeTab::MouseDown). Both carry the
	// CLICKED tab's index, which a right-click does not make the front one.
	if (msg->what == gui::MSG_TAB_CLOSE_AT) {
		CloseTabAt(msg->GetInt32("index", -1));
		return;
	}
	if (msg->what == gui::MSG_TAB_CLOSE_INACTIVE) {
		if (Container() != nullptr)
			_CloseInactiveTabs(Container()->TabAt(msg->GetInt32("index", -1)));
		return;
	}
#ifdef HCC_BENCH
	// Bench-only: replay what Filler::OnDropMessage does after
	// _ValidDragAndDrop passes, for tab "from" dropped on empty strip.
	if (msg->what == 'DRPF') {
		BMessage drag('DRAG');
		drag.AddPointer("tab", Container()->TabAt(msg->GetInt32("from", 0)));
		drag.AddPointer("tab_container", Container());
		Container()->OnDropTab(nullptr, &drag);
		return;
	}
	// Bench-only: type into tab N and send.
	if (msg->what == 'BSND') {
		if (ChatTabView* t = TabAt(msg->GetInt32("tab", 0))) {
			t->SetInputText(msg->GetString("text", ""));
			t->SendTurn();
		}
		return;
	}
	// Bench-only: export tab N's transcript to "path".
	if (msg->what == 'BXPT') {
		if (ChatTabView* t = TabAt(msg->GetInt32("tab", 0)))
			t->ExportTranscript(msg->GetString("path", "/tmp/hcc-x.md"));
		return;
	}
#endif
	GTabView::MessageReceived(msg);
}


ChatWindow::ChatWindow(const config::Auth& auth, const std::string& model,
                        int maxTokens, const std::string& systemPrompt,
                        int notifyMinSec, const std::string& workingDir,
                        const std::string& initialPrompt, bool autoSend,
                        int32 prefsSlot)
	// NOT B_QUIT_ON_WINDOW_CLOSE: that quits the application whenever any
	// window closes, which made the "only quit when this is the last chat
	// window" logic in QuitRequested() dead code. With Cmd-N (and tabs)
	// that would close every conversation when one window is dismissed.
	// B_DOCUMENT_WINDOW_LOOK (from f71c422): the resize corner and the
	// slightly heavier border suit a window that holds work.
	: BWindow(BRect(100, 100, 900, 680), "Claude",
	           B_DOCUMENT_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL, 0)
{
	// Try to load the Genio theme and language set. This must happen before
	// _BuildLayout, which hands the styler to the tab view.
	const std::string themePath = styling::FindDefaultTheme();
	const std::string langsDir  = styling::FindLanguagesDir();
	if (!themePath.empty() && fTheme.LoadFile(themePath)
	    && !langsDir.empty()  && fLangSet.LoadDir(langsDir)) {
		fStyler = new styling::CodeStyler(fTheme, fLangSet);
	}

	// The conversation is built here but owned by the tab: _BuildLayout
	// hands it straight to the ChatTabView it creates, because everything
	// the layout reads (model, system prompt, max tokens, working dir) is
	// reached through _Session(), which resolves through that tab.
	//
	// The tab sets the sink target to itself (see ChatTabView::AdoptSession
	// and ::AttachedToWindow) — deliberately NOT to this window, so that a
	// background tab keeps streaming into its own transcript.
	auto session = std::make_unique<ChatSession>(auth, model, maxTokens,
	                                             systemPrompt, workingDir);
	session->SetNotifyMinSeconds((notifyMinSec < 0) ? 0 : notifyMinSec);

	// Only a plain launch restores the previous tabs. When Genio (or --prompt)
	// asks about something specific, that is the whole intent of the launch
	// and old conversations would bury it.
	fAllowTabRestore = initialPrompt.empty();
	fPrefsSlot       = prefsSlot;

	_BuildMenuBar();
	_BuildLayout(std::move(session));

	// Update title with model name.
	_UpdateTitle();

	// Register keyboard shortcuts.
	AddShortcut('L', B_COMMAND_KEY, new BMessage(gui::MSG_CLEAR_OUTPUT));
	AddShortcut(',', B_COMMAND_KEY, new BMessage(gui::MSG_SETTINGS));
	AddShortcut('F', B_COMMAND_KEY, new BMessage(gui::MSG_FIND));
	// Font zoom. Bind both '+' and '=' (same key, unshifted) for zoom-in
	// so the user doesn't have to hold Shift.
	AddShortcut('+', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('=', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('-', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_OUT));
	AddShortcut('0', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_RESET));

	// Cmd-1..8 select that tab; Cmd-9 selects the LAST one regardless of
	// count, which is the convention in browsers and Terminal.
	for (int i = 1; i <= 9; ++i) {
		BMessage* pick = new BMessage(gui::MSG_SELECT_TAB);
		pick->AddInt32("index", (i == 9) ? -1 : i - 1);
		AddShortcut('0' + i, B_COMMAND_KEY, pick);
	}

	// Restore window frame, zoom, and last model from the prefs file.
	_LoadGuiPrefs();

	// A window opened for a specific project — Open Project, Open Recent,
	// Genio's 'ASKP' — is spawned with prefsSlot -1, so _LoadGuiPrefs
	// returns before it can restore a project_dir and nothing else assigns
	// one. The directory the window was opened for IS its project: adopt it
	// here, or the tree root, the team, the board and Open Recent all stay
	// pointed at nothing while the conversation alone works. Guarded on
	// empty so a restored window keeps the project it saved.
	if (fProjectDir.empty() && !workingDir.empty()) {
		_SetProjectDir(workingDir);
		// The session was built with that path as an explicit working-dir
		// override. Now that the same path is the project, drop the
		// override: it resolves identically through EffectiveWorkingDir,
		// and only then does the working path follow a later change of
		// project folder instead of being pinned to the original one.
		if (ChatSession* session = _Session())
			session->SetWorkingDir(std::string());
	}

	// Reconcile work orphaned by the PREVIOUS run, before any view can
	// show it: a task id never survives a restart, so a Doing card still
	// carrying one is work the app died under — closed as failed rather
	// than left claiming Doing forever. Jobs whose last run never wrote
	// an outcome get theirs for the same reason: "(running)" in the
	// schedule view must mean running NOW, not "quit mid-run last
	// Tuesday". Live ids (another window of this process) are skipped.
	if (!fProjectDir.empty()) {
		auto live = [](const std::string& id) {
			const subagent::Status s = subagent::Get(id);
			return s.known && s.state == subagent::State::Running;
		};
		board::SweepOrphans(fProjectDir, live);
		for (const schedule::Job& job : schedule::List(fProjectDir)) {
			if (job.lastRun == 0 || !job.lastStatus.empty()) continue;
			if (!job.lastTaskId.empty() && live(job.lastTaskId)) continue;
			schedule::NoteOutcome(job.path, "failed");
		}
	}

	// The mode, last: everything it rewrites exists (menus, split,
	// restored tabs) and every source of the project directory has had
	// its say — the prefs record above, or the launch path just adopted.
	// The PROJECT decides: no team on disk means Simple, whatever the
	// prefs claim, because Team mode is the team and there is nothing to
	// show. A saved choice (Settings, stashed by _LoadGuiPrefs) is
	// honoured only where it means something — a project that has one.
	// In Team mode the sidebar is visible at start, always (user
	// decision 2026-10-08): _BuildLayout builds it expanded and nothing
	// on the start path collapses it any more.
	{
		const bool hasTeam = _ProjectHasTeam();
		_SetTeamMode(hasTeam && (!fTeamModeChosen || fSavedTeamMode));
		// From here on the mode may follow the project as it changes.
		fModeSyncArmed = true;
	}

	// Seed the token bar's cost estimate from the (possibly restored)
	// model now that both the bar and final model are known.
	if (_Tab() != nullptr)
		_Tab()->UpdateTokenBarPrice();

	// Register this window as a live remote-control session so the phone
	// can /sessions list it and /session N route prompts here.
	_Session()->Register();

	// Seed an initial prompt supplied at launch (e.g. Genio's "Ask Claude
	// to fix this" via --prompt or the 'ASKP' message). Prefill the input
	// box so the user can review/edit it; auto-send only if explicitly
	// requested. Posted (not called inline) so it runs after the window is
	// shown and the layout has settled.
	if (!initialPrompt.empty() && _Tab() != nullptr) {
		_Tab()->SetInputText(initialPrompt);
		if (autoSend) {
			BMessage send(gui::MSG_SEND);
			PostMessage(&send);
		} else {
			_Tab()->FocusInput();
		}
	}
}

ChatWindow::~ChatWindow()
{
	// First: its thread posts to this window and runs ssh children; stop
	// it (it kills any probe in flight) before anything else goes away.
	fBenchMonitor.reset();
	// Stop and join any surviving worker HERE, in the destructor body — not
	// in ~ChatSession. The session is owned by the tab, which is a child
	// view destroyed by ~BWindow, i.e. AFTER this body has run and after
	// fRemote has been destroyed. A worker still running at that point
	// would hold a borrowed pointer to a freed RemoteControl.
	// QuitRequested normally joins first; this is the defensive path.
	if (_Tab() != nullptr)
		_Tab()->Shutdown();
	// fMdRenderer and fSpinnerTimer belong to ChatTabView and are freed by
	// ~ChatTabView when the view hierarchy is torn down. Deleting them here
	// as well was a double-free: this destructor body runs first, then
	// BWindow deletes its children and ~ChatTabView frees them again.
	//
	// fStyler is owned here and borrowed by the tab; the tab's destructor
	// does not touch it.
	delete fStyler;
	delete fExportPanel;
	delete fBrowsePanel;
}

// ---------------------------------------------------------------------------
// _BuildMenuBar — native BMenuBar with File, Edit, View, Tools, Model,
// Windows and Help menus.
// ---------------------------------------------------------------------------

void ChatWindow::_BuildMenuBar()
{
	fMenuBar = new BMenuBar("menubar");

	// ── File ────────────────────────────────────────────────────────────────
	BMenu* fileMenu = new BMenu("File");
	// New Session spawns a fresh window with its own live session, so the
	// phone can /sessions list and /session N switch between them. Targets
	// be_app (the application) which owns window creation.
	// "New Window", not "New Session": a window is a project (§12.1), and
	// this opens an empty one that then asks which project it is for.
	// Calling it New Session invited the reading that it made another
	// conversation in the current project, which is what New Tab does.
	BMenuItem* newWin = new BMenuItem("New Window",
		new BMessage(gui::MSG_NEW_WINDOW), 'N');
	newWin->SetTarget(be_app);
	fileMenu->AddItem(newWin);

	// Open a project in a window of its own. Distinct from Project
	// Directory below, which re-points THIS window at another project.
	fileMenu->AddItem(new BMenuItem("Open Project" B_UTF8_ELLIPSIS,
		new BMessage(gui::MSG_OPEN_PROJECT), 'O'));

	// Populated from the preferences file; empty until a project has been
	// opened at least once.
	fRecentMenu = new BMenu("Open Recent");
	fileMenu->AddItem(new BMenuItem(fRecentMenu));
	_RefreshRecentMenu();

	// NOTE: there is deliberately no "move this conversation to another
	// window" command. A window IS a project (§12.1), so moving a tab
	// across windows means re-filing a conversation under a different
	// project — which this app does not do (user directive). Tabs are
	// reordered within their window and nothing leaves it. The machinery
	// that did it (DetachTab/AdoptTab, MSG_MOVE_TAB_TO, MSG_ADOPT_TAB)
	// was removed rather than hidden: a cross-looper view handoff that
	// nothing calls is a rot trap, not a feature in waiting.
	// Cmd-W closes the TAB, not the window. Declaring the shortcut on this
	// item replaces BWindow's built-in Cmd-W, which posts B_QUIT_REQUESTED
	// to the window and would take every other tab with it. Closing the
	// last tab still closes the window (ClaudeTabView::OnTabRemoved), so
	// the familiar behaviour survives where it is the only tab.
	fileMenu->AddItem(new BMenuItem("Close Tab",
		new BMessage(gui::MSG_CLOSE_TAB), 'W'));
	fileMenu->AddSeparatorItem();
	// App-wide default working directory. Deliberately NOT in the Settings
	// dialog: everything in there is per-session (and becomes per-tab in
	// phase 4), so a global living among them would be indistinguishable
	// from a session setting. The label carries the current value so the
	// menu itself answers "where do new tabs start?".
	fProjectDirItem = new BMenuItem("Project Directory" B_UTF8_ELLIPSIS,
		new BMessage(gui::MSG_PROJECT_DIR));
	fileMenu->AddItem(fProjectDirItem);
	fileMenu->AddSeparatorItem();
	fileMenu->AddItem(new BMenuItem("Settings\xE2\x80\xA6", // …
		new BMessage(gui::MSG_SETTINGS), ','));
	fileMenu->AddItem(new BMenuItem("Export Transcript\xE2\x80\xA6", // …
		new BMessage(gui::MSG_EXPORT), 'E'));
	fileMenu->AddSeparatorItem();
	// Restart belongs to the application, not this window: every window
	// saves, the app quits, and main() starts the executable again — the
	// way to pick up a new build without losing your place.
	fRestartItem = new BMenuItem("Restart", new BMessage(gui::MSG_RESTART));
	fRestartItem->SetTarget(be_app);
	fileMenu->AddItem(fRestartItem);
	fileMenu->AddItem(new BMenuItem("Quit",
		new BMessage(B_QUIT_REQUESTED), 'Q'));
	fMenuBar->AddItem(fileMenu);

	// ── Edit ────────────────────────────────────────────────────────────────
	BMenu* editMenu = new BMenu("Edit");
	// Copy comes first, as it does in every other Haiku app. The
	// transcript was selectable but had no copy path at all: BTextView
	// does not bind Cmd-C itself, so without a menu item the selection
	// could be made and then not taken anywhere.
	fCopyItem = new BMenuItem("Copy",
		new BMessage(gui::MSG_COPY_SELECTION), 'C');
	editMenu->AddItem(fCopyItem);
	editMenu->AddItem(new BMenuItem("Select All",
		new BMessage(gui::MSG_SELECT_ALL), 'A'));
	editMenu->AddItem(new BMenuItem("Copy Conversation as Markdown",
		new BMessage(gui::MSG_COPY_MARKDOWN)));
	editMenu->AddSeparatorItem();
	editMenu->AddItem(new BMenuItem("Clear Chat",
		new BMessage(gui::MSG_CLEAR_OUTPUT), 'L'));
	editMenu->AddItem(new BMenuItem("Find\xE2\x80\xA6", // …
		new BMessage(gui::MSG_FIND), 'F'));
	editMenu->AddSeparatorItem();
	editMenu->AddItem(new BMenuItem("Zoom In",
		new BMessage(gui::MSG_ZOOM_IN), '+'));
	editMenu->AddItem(new BMenuItem("Zoom Out",
		new BMessage(gui::MSG_ZOOM_OUT), '-'));
	editMenu->AddItem(new BMenuItem("Actual Size",
		new BMessage(gui::MSG_ZOOM_RESET), '0'));
	editMenu->AddSeparatorItem();
	editMenu->AddItem(new BMenuItem("Compact Conversation",
		new BMessage(gui::MSG_COMPACT), 'K'));
	editMenu->AddSeparatorItem();
	editMenu->AddItem(new BMenuItem("Clear Prompt History" B_UTF8_ELLIPSIS,
		new BMessage(gui::MSG_CLEAR_HISTORY)));
	fMenuBar->AddItem(editMenu);

	// ── View ────────────────────────────────────────────────────────────────
	BMenu* viewMenu = new BMenu("View");
	// WebPositive's "Show tabs if only one page is open", same wording
	// intent: when off, a lone tab hides the strip entirely.
	fTabBarItem = new BMenuItem("Always Show Tab Bar",
		new BMessage(gui::MSG_TOGGLE_TAB_BAR));
	viewMenu->AddItem(fTabBarItem);
	viewMenu->AddSeparatorItem();
	// The docked project tree (conversations now, files later). Marked
	// while shown; _ToggleSessionList keeps the mark and the split in step.
	// The board is a tab: a kanban wants width, and the sidebar is the
	// wrong shape for four columns, but a tab has the whole window. The
	// same views open as windows from the Windows menu.
	// The project views. Captured so Simple mode can take them out of the
	// menu entirely rather than grey them out: in Simple mode they do not
	// exist, and a disabled row that never enables is just clutter. The
	// menu and index are recorded with each so Team mode restores the
	// original order in the menu the item actually belongs to.
	auto teamView = [&](BMenu* menu, BMenuItem* item) {
		menu->AddItem(item);
		fTeamViewItems.push_back({ item, menu, menu->CountItems() - 1 });
		return item;
	};
	teamView(viewMenu, new BMenuItem("Board",
		new BMessage(gui::MSG_SHOW_BOARD), 'B', B_SHIFT_KEY));
	// The feed reads the board, so it sits next to it: what the team has
	// handed to each other, oldest first.
	teamView(viewMenu, new BMenuItem("Activity",
		new BMessage(gui::MSG_SHOW_ACTIVITY), 'A', B_SHIFT_KEY));
	// Reports last of the three: the board is what is being worked on,
	// the feed is what just happened, and this is the written account
	// read afterwards.
	teamView(viewMenu, new BMenuItem("Reports",
		new BMessage(gui::MSG_SHOW_REPORTS), 'R', B_SHIFT_KEY));

	// The schedule, after the three that look backwards: this is the only
	// view whose contents look forwards — what the project will do next,
	// on its own.
	teamView(viewMenu, new BMenuItem("Scheduled Jobs",
		new BMessage(gui::MSG_SHOW_SCHEDULE), 'J', B_SHIFT_KEY));

	// The tech lead's conversation, by key. The lead is the team's
	// doorway — the one member the user talks to — so reaching them is
	// a navigation act, not a hunt through the sidebar. Team-only, like
	// the four views above: Simple mode has nobody to open.
	teamView(viewMenu, new BMenuItem("Tech Lead",
		new BMessage(gui::MSG_SHOW_TECH_LEAD), 'T', B_SHIFT_KEY));

	// Docs, after the team views and deliberately NOT one of them: the
	// project's documentation (README, ROADMAP, docs/) exists whenever
	// the project does, so this row survives Simple mode where the four
	// above do not.
	viewMenu->AddItem(new BMenuItem("Docs",
		new BMessage(gui::MSG_SHOW_DOCS), 'D', B_SHIFT_KEY));
	// Usage, and not a team view either: the account's allowance is spent
	// by one person working alone exactly as it is by a team.
	viewMenu->AddItem(new BMenuItem("Usage",
		new BMessage(gui::MSG_SHOW_USAGE), 'U', B_SHIFT_KEY));

	fSidebarItem = new BMenuItem("Project Sidebar",
		new BMessage(gui::MSG_TOGGLE_SESSIONS), 'B');
	fSidebarItem->SetMarked(true);
	viewMenu->AddItem(fSidebarItem);
	fInputItem = new BMenuItem("Input",
		new BMessage(gui::MSG_TOGGLE_INPUT), 'I');
	fInputItem->SetMarked(true);   // input bar is shown by default
	viewMenu->AddItem(fInputItem);
	viewMenu->AddSeparatorItem();
	// Fullscreen, Terminal's gesture and Terminal's shortcut (Cmd-Enter):
	// the window covers the screen with no border and no menu bar, and the
	// same key brings it back. Not a team view — a Simple window gets it
	// too.
	//
	// The shortcut is declared on the ITEM and nowhere else. BMenuItem
	// registers it in the window's shortcut table when the menu is
	// installed, so it keeps working while the menu bar is hidden — which
	// is what stops fullscreen being a room with no door. A second
	// AddShortcut for the same key would replace that registration, so
	// there deliberately isn't one.
	fFullScreenItem = new BMenuItem("Fullscreen",
		new BMessage(gui::MSG_FULLSCREEN), B_ENTER);
	viewMenu->AddItem(fFullScreenItem);
	fMenuBar->AddItem(viewMenu);

	// ── Tools ───────────────────────────────────────────────────────────────
	// Ludicrous mode: auto-approves every tool permission for the session.
	// The menu item carries a checkmark that mirrors api::g_ludicrous_mode.
	BMenu* toolsMenu = new BMenu("Tools");
	fLudicrousItem = new BMenuItem(
		"\xE2\x9A\xA1 Ludicrous Mode  \xE2\x80\x94  auto-approve all tools",
		new BMessage(gui::MSG_LUDICROUS));
	fLudicrousItem->SetMarked(api::g_ludicrous_mode.load());
	toolsMenu->AddItem(fLudicrousItem);

	// Plan mode: read-only research. Claude gets only non-mutating tools
	// and is asked to propose a plan instead of acting. Plan mode is
	// per-session, so the checkmark mirrors the FRONT TAB's session and is
	// resynced by _SyncChromeToSession on every tab change. The menu bar is
	// built before the first tab exists, so it seeds from the process
	// default (a config- or CLI-set plan mode).
	fPlanItem = new BMenuItem(
		"\xF0\x9F\x93\x8B Plan Mode  \xE2\x80\x94  read-only; propose a plan first",
		new BMessage(gui::MSG_PLAN_MODE));
	fPlanItem->SetMarked(api::g_plan_mode.load());
	toolsMenu->AddItem(fPlanItem);

	// Remote control: starts a background Telegram poller so allowed users can
	// drive turns on this machine. The checkmark mirrors fRemote's running
	// state, kept in sync by _ToggleRemote(). The item is disabled (grayed
	// out) when there is no valid Telegram config, so it is visibly
	// unavailable rather than erroring on click.
	fRemoteItem = new BMenuItem(
		"\xF0\x9F\x93\xA1 Remote Control  \xE2\x80\x94  Telegram bridge",
		new BMessage(gui::MSG_REMOTE_CONTROL));
	fRemoteItem->SetMarked(false);
	std::string remoteWhy;
	const bool remoteConfigured =
		telegram::RemoteControl::ConfigIsValid(config::Load(), &remoteWhy);
	fRemoteItem->SetEnabled(remoteConfigured);
	toolsMenu->AddItem(fRemoteItem);

	// Skills: one item per installed Agent Skill, so the GUI can run them
	// the way the CLI's /skill-name does. Built once here; _RefreshSkillMenu
	// repopulates it after /learn writes a new skill.
	toolsMenu->AddSeparatorItem();
	fSkillMenu = new BMenu("Skills");
	toolsMenu->AddItem(fSkillMenu);
	_RefreshSkillMenu();

	// Learn a skill: distil the current conversation (or whatever sources
	// the user names) into a reusable SKILL.md. Not a toggle — it runs a
	// turn, so it sits below a separator with the other actions.
	toolsMenu->AddItem(new BMenuItem(
		"\xF0\x9F\x8E\x93 Learn a Skill\xE2\x80\xA6",   // 🎓 …
		new BMessage(gui::MSG_LEARN_SKILL)));
	fMenuBar->AddItem(toolsMenu);

	// ── Model ───────────────────────────────────────────────────────────────
	// The model is per-ChatSession, so this menu always acts on the FRONT
	// TAB and is resynced by _SyncChromeToSession on every tab change, the
	// same way the Plan Mode checkmark is. Created empty because the menu
	// bar is built before the first tab exists; _PopulateModelMenu() fills
	// it once a session is available, and MSG_MODELS_READY replaces the
	// fallback list with the live one.
	fModelMenu = new BMenu("Model");
	fMenuBar->AddItem(fModelMenu);

	// ── Windows ─────────────────────────────────────────────────────────────
	// Every project view can be a tab (View menu) or a window of its own,
	// and the windowed forms are gathered here: a window is the only way to
	// watch cards move while a turn runs in the conversation a tab would
	// cover. Same names as in View, because they are the same views — the
	// menu they are under says which form you get, so "in New Window" on
	// every row would only repeat the title.
	//
	// The menu STAYS in Simple mode: Docs is not a team view, so the menu
	// is no longer all-team and _SetTeamMode only removes the four team
	// rows, leaving Docs alone on it. (It used to leave the bar entirely,
	// when every row it had was a team view.)
	//
	// Next to last, before Help, where a window menu sits in every other
	// app that has one.
	BMenu* windowsMenu = new BMenu("Windows");
	teamView(windowsMenu, new BMenuItem("Board",
		new BMessage(gui::MSG_SHOW_BOARD_WIN)));
	teamView(windowsMenu, new BMenuItem("Activity",
		new BMessage(gui::MSG_SHOW_ACTIVITY_WIN)));
	teamView(windowsMenu, new BMenuItem("Reports",
		new BMessage(gui::MSG_SHOW_REPORTS_WIN)));
	teamView(windowsMenu, new BMenuItem("Scheduled Jobs",
		new BMessage(gui::MSG_SHOW_SCHEDULE_WIN)));
	windowsMenu->AddItem(new BMenuItem("Docs",
		new BMessage(gui::MSG_SHOW_DOCS_WIN)));
	windowsMenu->AddItem(new BMenuItem("Usage",
		new BMessage(gui::MSG_SHOW_USAGE_WIN)));
	fMenuBar->AddItem(windowsMenu);

	// ── Help ────────────────────────────────────────────────────────────────
	BMenu* helpMenu = new BMenu("Help");
	helpMenu->AddItem(new BMenuItem("Documentation",
		new BMessage(gui::MSG_HELP_DOCS)));
	helpMenu->AddItem(new BMenuItem("Show Markdown Demo",
		new BMessage(gui::MSG_DEMO_MARKDOWN)));
	helpMenu->AddSeparatorItem();
	helpMenu->AddItem(new BMenuItem("Diagnostics\xE2\x80\xA6", // …
		new BMessage(gui::MSG_DIAGNOSTICS)));
	helpMenu->AddItem(new BMenuItem("About Claude\xE2\x80\xA6", // …
		new BMessage(gui::MSG_ABOUT)));
	fMenuBar->AddItem(helpMenu);

	// NOTE: the menu bar is added to the window's layout (as the top row)
	// in _BuildLayout, not AddChild'd here — mixing a manually-added menu
	// bar with a window-wide BLayoutBuilder layout makes the layout cover
	// the full height (including under the menu bar), which on resize
	// pushes the bottom input bar off-screen.
}

// ---------------------------------------------------------------------------
// Fullscreen
// ---------------------------------------------------------------------------

// View ▸ Fullscreen (Cmd-Enter). Terminal's gesture, and Terminal's
// implementation: remember the frame, drop the border, hide the menu bar
// and take the whole screen; the same key restores all three.
//
// The menu bar is HIDDEN rather than removed so its items keep their
// shortcuts — BMenuItem registers those with the window when the menu is
// installed, and hiding a view does not uninstall it. Removing the bar
// would silently take Cmd-Enter (and Cmd-Q, and the rest) with it.
//
// The frame is restored before the look so the window is never briefly a
// bordered window the size of the screen, which a tiling-unaware
// Deskbar replicant can latch onto.
void ChatWindow::_ToggleFullScreen()
{
	BScreen screen(this);
	if (!screen.IsValid()) return;

	if (!fFullScreen) {
		fRestoreFrame = Frame();
		if (fMenuBar != nullptr && !fMenuBar->IsHidden())
			fMenuBar->Hide();
		SetLook(B_NO_BORDER_WINDOW_LOOK);
		// B_NOT_MOVABLE as well as B_NOT_RESIZABLE: with no border there
		// is nothing to drag, but Cmd-dragging the body would still move
		// the window off the screen it is supposed to be filling.
		SetFlags(Flags() | B_NOT_RESIZABLE | B_NOT_MOVABLE);
		MoveTo(screen.Frame().LeftTop());
		ResizeTo(screen.Frame().Width(), screen.Frame().Height());
		fFullScreen = true;
	} else {
		SetFlags(Flags() & ~(B_NOT_RESIZABLE | B_NOT_MOVABLE));
		if (fMenuBar != nullptr && fMenuBar->IsHidden())
			fMenuBar->Show();
		MoveTo(fRestoreFrame.LeftTop());
		ResizeTo(fRestoreFrame.Width(), fRestoreFrame.Height());
		SetLook(B_DOCUMENT_WINDOW_LOOK);
		fFullScreen = false;
	}

	if (fFullScreenItem != nullptr) fFullScreenItem->SetMarked(fFullScreen);
}


// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

void ChatWindow::_BuildLayout(std::unique_ptr<ChatSession> session)
{
	// The tab MUST be created and must adopt the session before anything
	// else here, because _Session() resolves through it: the model picker
	// and the settings dialog below are both built from session state.
	// Building them first dereferenced a null session and segfaulted on
	// startup.
	//
	// The tab is not attached to a looper yet (the layout builder adds it
	// below), so AdoptSession cannot set the sink target here —
	// ChatTabView::AttachedToWindow does it when the subtree is attached.
	//
	// The chat surface is the content of a tab. With one tab the strip is
	// hidden, so this is pixel-identical to the pre-tabs layout. Held in a
	// local, not a member: _Tab() resolves the front tab through the tab
	// view, and it cannot answer until the tab has actually been added.
	ChatTabView* firstTab = new ChatTabView(fStyler);
	firstTab->AdoptSession(std::move(session));
	fTabView = new ClaudeTabView("tabs", this);
	fTabView->AddTab(firstTab->TabLabel().c_str(), firstTab);

	// ── Model picker ─────────────────────────────────────────────────────────
	// The menu itself is a top-level Model menu on the menu bar (built in
	// _BuildMenuBar); it only needs filling now that a session exists.
	_PopulateModelMenu();

	// ── Settings dialog (separate window, created hidden) ─────────────────────
	// The dialog holds the per-session settings only. The model picker used
	// to be reparented in here, which buried it two clicks deep and meant
	// re-marking it cost a cross-looper Lock(); it now lives on the menu bar.
	fSettings = new SettingsDialog(this,
	                               _Session()->MaxTokens(),
	                               _Session()->NotifyMinSeconds(),
	                               working_dir_for_display(
	                                   _Session()->WorkingDir(), fProjectDir));

	// ── Project sidebar + tabs, side by side ─────────────────────────────────
	// The tree is the Genio-style project panel: this window's saved
	// conversations (and later its files). It is split item 0 so it can be
	// collapsed rather than hidden — collapsing keeps the layout honest,
	// and the splitter is zeroed while collapsed so no gutter is left
	// behind (the defect that got the previous sidebar floated out).
	fTree = new ProjectTreeView(this);
	BScrollView* treeScroll = new BScrollView("treescroll", fTree,
		0, false, true, B_NO_BORDER);

	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fMenuBar, 0.0f)
		.AddSplit(B_HORIZONTAL, 0.0f)
			.GetSplitView(&fSplit)
			.Add(treeScroll, 0.22f)
			.Add(fTabView, 1.0f)
		.End()
	.End();
	fSplit->SetCollapsible(0, true);
	fSplit->SetCollapsible(1, false);
	// Remember the native splitter width so a collapsed sidebar (splitter
	// zeroed, no gutter) can be restored to exactly the system look.
	fSplitterSize = fSplit->SplitterSize();
	_RefreshSessionList();

	// ── Window minimum size ─────────────────────────────────────────────────
	// A BSplitView (and a layout group holding a manually-resized child) will
	// NOT shrink a child below its minimum size — instead it lets the child
	// overflow past the window edge, clipping content. Vertically that hangs
	// the input pane off the bottom; horizontally it pushes the Send/Stop/
	// Clear button column off the right edge. The only robust fix — and what
	// Genio relies on for its Console I/O tab — is to forbid the window from
	// ever being smaller than what the layout genuinely needs, using the
	// views' real derived minimums (not magic numbers, and not Frame(), which
	// is still empty before the first layout pass).

	const float kMenuH = fMenuBar ? fMenuBar->PreferredSize().height
	                              : ScalePx(20.0f);
	// Reserved unconditionally — see minH below.
	const float kTabStripH = ScalePx(26.0f);
	// The tab computes its own content floors while it still has the local
	// views in scope; the window only adds the menu bar and frame slack.
	// The tab strip is hidden at one tab but appears at two, so its height
	// belongs in the floor from the start — otherwise opening a second tab
	// in an already-minimal window would clip the input pane.
	const float minH = kMenuH + kTabStripH + firstTab->MinContentHeight()
	                 + ScalePx(8.0f) /*frame slack*/;

	// Horizontal floor: the window must be at least as wide as the widest of
	// its full-width rows — the input bar (input field + button column) and
	// the chat area (chat split + token bar) — plus a little frame slack, so
	// the button column is never pushed off the right edge.
	const float minW = firstTab->MinContentWidth();
	SetSizeLimits(minW, 32767, minH, 32767);
	fWindowMinH = minH;
	fWindowMinW = minW;

	// The session browser is a separate floating window created on demand by
	// View ▸ Sessions; nothing to hide here.

	// Enlarge the default window on HiDPI so the initial size stays
	// proportional to the scaled widgets (the constructor's BRect is the
	// 1x baseline of 800x580). Only grow — never shrink below the default.
	const float scale = gui_scale();
	if (scale > 1.0f) {
		ResizeTo(std::ceil(800.0f * scale), std::ceil(580.0f * scale));
		CenterOnScreen();
	}

	// Load persisted prompt history so Up/Down recalls prompts from previous
	// GUI sessions (a plain-text file, separate from the CLI's libedit
	// repl_history).
	if (_Tab() != nullptr) {
		_Tab()->LoadPromptHistory(paths::GuiHistoryPath());

		// Give input focus on startup.
		_Tab()->FocusInput();
	}
}

void ChatWindow::_PopulateModelMenu()
{
	// Needs a conversation for the current model and the auth to fetch
	// with; there is always one at build time, but a caller running with
	// the board tab in front would otherwise crash here.
	if (fModelMenu == nullptr || _Session() == nullptr) return;

	// Populate immediately with the hard-coded fallback so the menu is
	// usable right away, then kick off a background fetch to replace it.
	auto addItem = [&](const std::string& id, const std::string& label, bool mark) {
		BMessage* msg = new BMessage(gui::MSG_MODEL_PICK);
		msg->AddString("model", id.c_str());
		BMenuItem* item = new BMenuItem(label.c_str(), msg);
		if (mark) item->SetMarked(true);
		fModelMenu->AddItem(item);
	};

	bool found = false;
	for (int i = 0; kKnownModels[i] != nullptr; ++i) {
		bool mark = (_Session()->Model() == kKnownModels[i]);
		if (mark) found = true;
		addItem(kKnownModels[i], kKnownModels[i], mark);
	}
	if (!found) {
		// Current model not in fallback list — add it at top, marked.
		BMessage* msg = new BMessage(gui::MSG_MODEL_PICK);
		msg->AddString("model", _Session()->Model().c_str());
		BMenuItem* item = new BMenuItem(_Session()->Model().c_str(), msg);
		item->SetMarked(true);
		fModelMenu->AddItem(item, 0);
	}
	fModelMenu->SetRadioMode(true);

	// Background fetch — replace menu items when results arrive.
	const config::Auth auth = _Session()->Auth();
	std::thread([auth, this]() {
		std::vector<models::ModelEntry> fetched = models::FetchModels(auth);
		if (fetched.empty()) return;
		// Pack ids into a BMessage and post to ourselves.
		BMessage* ready = new BMessage(gui::MSG_MODELS_READY);
		for (const auto& e : fetched) {
			ready->AddString("id",   e.id.c_str());
			ready->AddString("name", e.display_name.c_str());
		}
		BMessenger(this).SendMessage(ready);
		delete ready;
	}).detach();
}

void ChatWindow::_RepositionOverlays()
{
	// No floating overlays remain: the jump-to-newest button now lives in
	// the bottom button column and is positioned by the layout. Kept as a
	// hook so FrameResized has somewhere to call if an overlay returns.
}

// Re-assert the window's size limits after the base class has shown the
// window and the layout has run its first pass. A window-level BLayout
// otherwise overwrites the limits we set in _BuildLayout with the layout's
// own (too-wide) computed MinSize, which blocks horizontal shrinking.
void ChatWindow::Show()
{
	BWindow::Show();
	if (Lock()) {
		SetSizeLimits(fWindowMinW, 32767, fWindowMinH, 32767);
		Unlock();
	}

	// Start the project timer once the window is up. Once a minute
	// regardless of what any role asked for: the tick is where the
	// per-role intervals are checked, so a coarse, fixed heartbeat is
	// enough and keeps a role's schedule changeable without restarting
	// anything. Started here rather than in the constructor so a window
	// that is built but never shown never arms it.
	if (!fScheduleRunner) {
		fScheduleRunner = std::make_unique<BMessageRunner>(
			BMessenger(this), new BMessage(gui::MSG_SCHEDULE_TICK),
			60LL * 1000000LL);   // bigtime_t: microseconds
	}
}

// Recompute the input scroll view's maximum height so it never takes more
// than 30 % of the window height (with a hard floor of kMinLines).
void ChatWindow::FrameResized(float w, float h)
{
	BWindow::FrameResized(w, h);

	// The BSplitView does not always track the window's content width on a
	// live resize — it leaves its children (and thus the chat column) frozen
	// at their previous width, pushing content off the right edge. Nudging
	// just the split's layout makes it re-fit its items to the new width.
	if (fSplit) {
		fSplit->InvalidateLayout(true);
		fSplit->Relayout();
	}
	// Everything below the menu bar belongs to the tab, which knows which
	// of its own widgets need a nudge on a live resize.
	if (_Tab() != nullptr)
		_Tab()->OnWindowResized(fInputItem != nullptr && fInputItem->IsMarked());

	_RepositionOverlays();
}

// ---------------------------------------------------------------------------
// MessageReceived
// ---------------------------------------------------------------------------

void ChatWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {

	// ── User initiated actions ───────────────────────────────────────────────
	// Menu items and shortcuts are window chrome, so they land here; the
	// work itself is per-tab and is forwarded to the front tab. (Messages
	// from the tab's own controls and from its session sink go straight to
	// ChatTabView::MessageReceived and never reach this switch.)
	case gui::MSG_SEND:
		if (_Tab() != nullptr && !_Tab()->IsBusy()) _Tab()->SendTurn();
		break;

	case gui::MSG_CANCEL:
		if (_Tab() != nullptr) _Tab()->CancelTurn();
		break;

	case gui::MSG_CLOSE_TAB: {
		if (fTabView == nullptr) break;
		ChatTabView* const tab = _Tab();
		// A colleague answering an Ask here cannot be interrupted from
		// this side; _CloseTab refuses outright. Say so instead of
		// offering a confirmation that would be declined a moment later.
		if (tab != nullptr && tab->IsDelegated()) {
			BAlert* busy = new BAlert("Close Tab",
			    "A colleague is using this conversation to answer a "
			    "request.\n\nThe tab cannot be closed until they finish.",
			    "OK", nullptr, nullptr,
			    B_WIDTH_AS_USUAL, B_INFO_ALERT);
			busy->Go();
			break;
		}
		// Confirm only when a turn is actually running (TABS_PLAN §9.2,
		// decision 3): closing mid-turn discards the reply, and the worker
		// is cancelled and joined on the way out.
		if (tab != nullptr && tab->IsBusy()) {
			BAlert* confirm = new BAlert("Close Tab",
			    "This conversation has a reply in progress.\n\n"
			    "Closing the tab will cancel it.",
			    "Cancel", "Close Tab", nullptr,
			    B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			confirm->SetShortcut(0, B_ESCAPE);
			if (confirm->Go() != 1) break;
		}
		fTabView->CloseFrontTab();
		break;
	}

	case gui::MSG_SELECT_TAB: {
		int32 index = 0;
		if (fTabView == nullptr || msg->FindInt32("index", &index) != B_OK)
			break;
		if (index < 0) fTabView->SelectLastTab();
		else           fTabView->SelectTabAt(index);
		break;
	}

	case gui::MSG_TOGGLE_TAB_BAR:
		if (fTabView != nullptr) {
			const bool on = !fTabView->AlwaysShowTabBar();
			fTabView->SetAlwaysShowTabBar(on);
			if (fTabBarItem) fTabBarItem->SetMarked(on);
			_SaveGuiPrefs();
		}
		break;

	case gui::MSG_NEW_TAB:
		_NewTab();
		break;

	case gui::MSG_NEW_CHAT:
		if (_Tab() != nullptr) _Tab()->NewChat();
		break;

	case gui::MSG_CLEAR_OUTPUT:
		if (_Tab() != nullptr) _Tab()->ClearOutput();
		break;

	case gui::MSG_JUMP_BOTTOM:
		if (_Tab() != nullptr) _Tab()->ScrollToBottom();
		break;

	case gui::MSG_SETTINGS:
		// fSettings is a separate BWindow (its own looper); lock it before
		// touching its views from this (the main window's) thread.
		if (fSettings && fSettings->Lock()) {
			// Null whenever the front tab is not a conversation (the board
			// tab). The per-session half of the dialog is then skipped;
			// the project half still applies.
			ChatSession* const session = _Session();
			if (fSettings->IsOpen()) {
				// Dialog is open — closing it: read back edited values.
				// The system prompt, the working directory and the role
				// are deliberately NOT read back: they are no longer in
				// the dialog, and writing them from absent widgets would
				// blank them. See settings_dialog.h for why each went.
				if (session != nullptr) {
					session->SetMaxTokens(fSettings->MaxTokens());
					session->SetNotificationsEnabled(
						fSettings->NotificationsEnabled());
					session->SetNotifyMinSeconds(fSettings->NotifyMinSeconds());
				}

				// The mode is the window's, not the session's, and changing
				// it rebuilds most of the chrome — so it is applied last
				// and only when it actually changed.
				//
				// Switching a team-less project INTO Team mode creates the
				// team: Team mode is the team, and granting it to a project
				// with nobody on it is what used to produce a sidebar and
				// four empty views. If creation fails the mode does not
				// change — _CreateTeamFromTemplate has already said why,
				// and a second alert here would only repeat it.
				if (fSettings->TeamMode() != fTeamMode) {
					const bool wantTeam = fSettings->TeamMode();
					bool allowed = true;
					if (wantTeam && !_ProjectHasTeam())
						allowed = _CreateTeamFromTemplate();
					if (allowed) {
						// An explicit answer, so it outlives a project
						// whose team file comes and goes.
						fTeamModeChosen = true;
						_SetTeamMode(wantTeam);
						_RefreshSessionList();
					} else {
						fSettings->SetTeamMode(fTeamMode);
					}
				}

				// The project default is per-window and lives on the
				// project directory itself, so it is written straight to
				// the attribute rather than into any session or prefs.
				const std::string projectModel = fSettings->ProjectDefaultModel();
				if (projectModel != fProjectDefaultModel && !fProjectDir.empty()) {
					if (config::WriteProjectDefaultModel(fProjectDir, projectModel))
						fProjectDefaultModel = projectModel;
				}
			} else {
				// Opening: the project section is not covered by the
				// per-tab SetValues sync, so populate it here. The id list
				// comes from the Model menu so the two can't disagree.
				fSettings->SetProject(fProjectDir, fProjectDefaultModel, _ModelIds());
				fSettings->SetTeamMode(fTeamMode);
			}
			fSettings->Toggle();
			fSettings->Unlock();
		}
		break;

	case gui::MSG_NEW_BUILD: {
		// A newer executable is on disk (build_watch.h). Quiet and
		// non-modal: the Restart item says so, and the conversation in
		// front gets one line. Never a restart on its own — the user may
		// be mid-turn, and File ▸ Restart asks first when anything is.
		const bool first = fRestartItem != nullptr
			&& std::string(fRestartItem->Label()) == "Restart";
		if (fRestartItem != nullptr)
			fRestartItem->SetLabel("Restart to Use New Build");
		if (first && _Tab() != nullptr)
			_Tab()->AppendNotice("\xF0\x9F\x94\x84 A new build of Claude is "
				"on disk \xE2\x80\x94 File \xE2\x96\xB8 Restart to Use New "
				"Build picks it up, keeping your tabs.\n");   // 🔄 — ▸
		break;
	}

	case gui::MSG_OPEN_PROJECT: {
		// Same picker as Project Directory, but the reply opens a new
		// window instead of re-pointing this one.
		BFilePanel* panel = new BFilePanel(B_OPEN_PANEL,
		                                   new BMessenger(this),
		                                   nullptr, B_DIRECTORY_NODE, false,
		                                   new BMessage(gui::MSG_OPEN_PROJECT_PICKED));
		panel->SetButtonLabel(B_DEFAULT_BUTTON, "Open");
		panel->Show();
		break;
	}

	case gui::MSG_OPEN_PROJECT_PICKED: {
		entry_ref ref;
		if (msg->FindRef("refs", &ref) != B_OK) break;
		BEntry entry(&ref);
		BPath  path;
		if (!entry.Exists() || !entry.IsDirectory()
		    || entry.GetPath(&path) != B_OK) {
			BAlert* bad = new BAlert("Open Project",
			    "That is not a directory that exists.",
			    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			bad->Go();
			break;
		}
		_OpenProjectInNewWindow(path.Path());
		break;
	}

	case gui::MSG_OPEN_RECENT: {
		const char* path = nullptr;
		if (msg->FindString("path", &path) != B_OK || path == nullptr) break;

		// A project can be deleted or unmounted between sessions. Say so
		// and drop it from the list rather than opening an empty window
		// pointed at nothing.
		BEntry entry(path);
		if (!entry.Exists() || !entry.IsDirectory()) {
			BAlert* gone = new BAlert("Open Recent",
			    "That project is no longer there.",
			    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			gone->Go();
			_ForgetRecentProject(path);
			break;
		}
		_OpenProjectInNewWindow(path);
		break;
	}

	case gui::MSG_PROJECT_DIR: {
		// Directory picker for the app-wide default. Its reply comes back
		// as MSG_PROJECT_DIR_PICKED so it is never confused with the
		// per-session working-dir panel or a plain file drop.
		BFilePanel* panel = new BFilePanel(B_OPEN_PANEL,
		                                   new BMessenger(this),
		                                   nullptr, B_DIRECTORY_NODE, false,
		                                   new BMessage(gui::MSG_PROJECT_DIR_PICKED));
		panel->SetButtonLabel(B_DEFAULT_BUTTON, "Choose");
		panel->Show();
		break;
	}

	case gui::MSG_PROJECT_DIR_PICKED: {
		entry_ref ref;
		if (msg->FindRef("refs", &ref) != B_OK) break;
		BEntry entry(&ref);
		BPath  path;
		// Validate here rather than per-turn: a bad default would otherwise
		// only surface as tool errors mid-conversation, because Bash fails
		// closed rather than running in the wrong tree.
		if (!entry.Exists() || !entry.IsDirectory()
		    || entry.GetPath(&path) != B_OK) {
			BAlert* bad = new BAlert("Project Directory",
			    "That is not a directory that exists.",
			    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			bad->Go();
			break;
		}
		_SetProjectDir(path.Path());
		// A different project means a different team — or none — so the
		// mode is re-derived before the record is written. Pointing a
		// team-less directory at a window left in Team mode is exactly
		// the case that used to show four empty views.
		fTeamModeChosen = false;
		_SyncModeToProject();
		_RefreshSessionList();
		_SaveGuiPrefs();
		break;
	}

	case gui::MSG_FIND: {
		// Like zoom: the front view gets the keystroke. The docs and
		// reports readers own a find bar of their own.
		BView* const front = fTabView != nullptr ? fTabView->FrontContent()
		                                         : nullptr;
		if (docs_ui::DocsView* docs =
				dynamic_cast<docs_ui::DocsView*>(front)) {
			docs->MessageReceived(msg);
			break;
		}
		if (reports_ui::ReportsView* reports =
				dynamic_cast<reports_ui::ReportsView*>(front)) {
			reports->MessageReceived(msg);
			break;
		}
		if (_Tab() != nullptr) _Tab()->ToggleFindBar();
		break;
	}

	// Zoom goes to whatever is actually IN FRONT. _Tab() answers null for
	// every non-conversation tab, so Cmd-+ over an open report or
	// document used to do nothing at all.
	case gui::MSG_ZOOM_IN:
		_ZoomFront(+1);
		break;

	case gui::MSG_ZOOM_OUT:
		_ZoomFront(-1);
		break;

	case gui::MSG_ZOOM_RESET:
		_ZoomFront(0);
		break;

	case gui::MSG_BUSY_SESSIONS: {
		// One beat of the tab strip's pulse: which conversations have a
		// turn in flight. Forwarded to the sidebar, whose rows breathe
		// in step with the tabs.
		if (fTree == nullptr) break;
		std::set<std::string> busy;
		const char* p = nullptr;
		for (int32 i = 0; msg->FindString("path", i, &p) == B_OK; ++i)
			if (p != nullptr && p[0] != '\0') busy.insert(p);
		fTree->SetBusySessions(busy);
		break;
	}

	case gui::MSG_TOGGLE_SESSIONS:
		_ToggleSessionList();
		break;

	case gui::MSG_TOGGLE_INPUT:
		// The pane belongs to the tab; the checkmark belongs to this menu.
		if (_Tab() != nullptr) {
			_Tab()->ToggleInput();
			if (fInputItem) fInputItem->SetMarked(_Tab()->InputVisible());
		}
		break;

	case gui::MSG_FULLSCREEN:
		_ToggleFullScreen();
		break;

	case gui::MSG_SESSION_SELECT:
		_LoadSelectedSession();
		break;

	case gui::MSG_SESSION_DELETE:
		_DeleteSelectedSession();
		break;

	case gui::MSG_SESSION_RENAME:
		_RenameSelectedSession();
		break;

	case gui::MSG_COMPACT:
		if (_Tab() != nullptr) _Tab()->LaunchCompact();
		break;

	case gui::MSG_LEARN_SKILL:
		if (_Tab() != nullptr) _Tab()->LaunchLearn();
		break;

	case gui::MSG_RUN_SKILL: {
		const char* skill = nullptr;
		if (_Tab() != nullptr && msg->FindString("skill", &skill) == B_OK
		    && skill != nullptr && skill[0])
			_Tab()->RunSkill(skill);
		break;
	}

	case gui::MSG_CLEAR_HISTORY: {
		// Confirm before wiping persisted prompt history.
		const size_t n = _Tab() != nullptr ? _Tab()->PromptHistoryCount() : 0;
		if (n == 0) {
			BAlert* none = new BAlert("Prompt History",
				"There are no saved prompts to clear.", "OK");
			none->SetType(B_INFO_ALERT);
			none->Go();
			break;
		}
		BString msg;
		msg.SetToFormat("Clear all %zu saved prompt%s? This cannot be undone.",
		                n, n == 1 ? "" : "s");
		BAlert* confirm = new BAlert("Clear Prompt History", msg.String(),
			"Cancel", "Clear", nullptr,
			B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		confirm->SetShortcut(0, B_ESCAPE);
		if (confirm->Go() == 1) {   // "Clear"
			if (_Tab() != nullptr) _Tab()->ClearPromptHistory();
			// Remove the on-disk file so the cleared state persists.
			BEntry(paths::GuiHistoryPath().c_str()).Remove();
		}
		break;
	}

	case gui::MSG_SESSION_NEW:
		// No current sender: nothing in the tree or the menus posts this.
		// Kept for a possible future sidebar New button. Pre-tabs this
		// wiped the front tab's conversation to start over in place; with
		// tabs, "new" means a new tab. The window is the project, so the
		// tab would land in the same project the browser is showing.
		_NewTab();
		_RefreshSessionList();
		break;

	case gui::MSG_NEW_ROLE_SESSION: {
		const char* role = nullptr;
		if (msg->FindString("role", &role) == B_OK && role && role[0])
			_NewSessionInRole(role);
		break;
	}

	case gui::MSG_ROLE_NEW:
		_NewRole();
		break;

	case gui::MSG_ROLE_EDIT: {
		const char* role = nullptr;
		if (msg->FindString("role", &role) == B_OK && role && role[0])
			_EditRole(role);
		break;
	}

	case gui::MSG_ROLE_DELETE: {
		const char* role = nullptr;
		if (msg->FindString("role", &role) == B_OK && role && role[0])
			_DeleteRole(role);
		break;
	}

	case gui::MSG_ROLE_SAVE:
		_SaveRole(msg);
		break;

	case gui::MSG_PERSON_RENAME:
		_RenamePerson();
		break;

	case gui::MSG_PERSON_PICTURE:
		_ChoosePersonPicture();
		break;

	case gui::MSG_PERSON_PICTURE_FILE: {
		// From the picker's "Choose file…": open the file panel for the
		// session the picker was bound to.
		const char* session = nullptr;
		if (msg->FindString("session", &session) == B_OK && session && session[0])
			_ChoosePersonPictureFile(session);
		break;
	}

	case gui::MSG_AVATAR_PICKED:
		_AvatarPicked(msg);
		break;

	case gui::MSG_BOARD_CHANGED:
		// Coalesced, not immediate. The board directory is watched, so a
		// task written here also arrives as B_NODE_MONITOR — refreshing
		// directly would do the whole expensive rebuild twice for one
		// change. Same debounce, same one refresh.
		_ScheduleTreeRefresh();
		break;

	case gui::MSG_UNREAD_CHANGED:
		// Just the counts: reading a message changes no board state, and
		// a full refresh would rebuild the feed being clicked in.
		_RefreshUnreadCounts();
		break;
	case gui::MSG_TASK_SET_STATUS: {
		const char* path = nullptr;
		int32 raw = 0;
		if (msg->FindString("path", &path) != B_OK || path == nullptr) break;
		if (msg->FindInt32("status", &raw) != B_OK) break;
		// A task with a turn in flight is not the user's to move: its
		// status is about to be written by the run that owns it.
		if (fRunningTasks.count(path)) break;
		const board::Status status = static_cast<board::Status>(raw);
		// Read the status it is leaving before overwriting it: a card
		// dragged out of Done must not auto-run. Run refuses a finished
		// task outright, and starting one here would silently replace a
		// Done note that is the only record of the work. Dragging it out
		// reopens it; double-click then redoes it deliberately.
		board::Task before;
		const bool wasDone = board::Read(path, before)
			&& before.status == board::Status::Done;
		board::SetStatus(path, status);
		// Dropping a card into In progress starts it, when it can be
		// started: the column means the work is happening, and a card
		// sitting there doing nothing is the board telling a lie.
		//
		// Quietly, though. A drop that cannot run — no such assignee,
		// or they are mid-turn — leaves the card in In progress and says
		// nothing, because a drag must not raise a modal dialog. The
		// card then shows no "running" marker, which is the honest
		// signal that it is waiting for you rather than working.
		if (status == board::Status::Doing && !wasDone) {
			if (_RunTask(path, /*quiet=*/true))
				break;      // It started, and refreshed on the way.
		}
		_RefreshSessionList();
		break;
	}

	case gui::MSG_TASK_PROGRESS: {
		// A tool finished inside a running task. Update the figure and
		// repaint that card only — deliberately NOT _RefreshSessionList,
		// which would re-read the session store, the agents and the board
		// several times a turn for a number that fits on one line.
		const char* path = nullptr;
		int32 tools = 0;
		if (msg->FindString("path", &path) != B_OK || path == nullptr) break;
		msg->FindInt32("tools", &tools);
		auto it = fRunningTasks.find(path);
		if (it == fRunningTasks.end()) break;
		it->second.tools = static_cast<int>(tools);
		if (fBoardWindow != nullptr && fBoardWindow->Lock()) {
			fBoardWindow->SetProgress(fRunningTasks);
			fBoardWindow->Unlock();
		}
		break;
	}

	case gui::MSG_SHOW_BOARD:
		_ToggleBoard();
		break;

	case gui::MSG_SHOW_BOARD_WIN:
		_ShowBoardInWindow();
		break;

	case gui::MSG_SHOW_ACTIVITY:
		_ToggleActivityWindow();
		break;

	case gui::MSG_SHOW_ACTIVITY_WIN:
		_ShowActivityInWindow();
		break;

	case gui::MSG_ACTIVITY_CLEAR_OLD:
		_ClearOldActivity();
		break;

	case gui::MSG_SHOW_TECH_LEAD:
		_ShowTechLead();
		break;

	case gui::MSG_SHOW_DOCS:
		_ToggleDocs();
		break;

	case gui::MSG_SHOW_DOCS_WIN:
		_ShowDocsInWindow();
		break;

	case gui::MSG_SHOW_USAGE:
		_ToggleUsage();
		break;

	case gui::MSG_SHOW_USAGE_WIN:
		_ShowUsageInWindow();
		break;

	case gui::MSG_SHOW_REPORTS:
		_ToggleReports();
		break;

	case gui::MSG_SHOW_REPORTS_WIN:
		_ShowReportsInWindow();
		break;

	// A report was filed (the Report tool) or removed. Re-read the
	// directory; the views ignore it when none is open.
	case gui::MSG_REPORTS_CHANGED:
		_FeedReports();
		break;

	case gui::MSG_SCHEDULE_TICK:
		_ScheduleTick();
		break;

	// A job was created, edited, paused or deleted — by the view, by the
	// Schedule tool, or on disk. Re-read the directory; the view ignores
	// it when it is not open.
	case gui::MSG_SCHEDULE_CHANGED:
		_FeedSchedule();
		break;

	case gui::MSG_SHOW_SCHEDULE:
		_ToggleSchedule();
		break;

	case gui::MSG_SHOW_SCHEDULE_WIN:
		_ShowScheduleInWindow();
		break;

	case gui::MSG_SCHEDULE_RUN_NOW:
		_RunScheduledJobNow(msg);
		break;

	// The editor dialog asking for a new job. Created here rather than in
	// the view because the project root lives on the window, and a second
	// copy of it in the view could only go stale when the project changes.
	case gui::MSG_SCHEDULE_NEW: {
		const char* title  = nullptr;
		const char* person = nullptr;
		const char* prompt = nullptr;
		int32 every = 0;
		int32 atMin = -1;
		int32 quietFrom = -1, quietTo = -1;
		if (fProjectDir.empty()) break;
		msg->FindInt32("at",        &atMin);
		msg->FindInt32("quietfrom", &quietFrom);
		msg->FindInt32("quietto",   &quietTo);
		if (msg->FindString("title",  &title)  != B_OK || title  == nullptr
		    || msg->FindString("person", &person) != B_OK || person == nullptr
		    || msg->FindString("prompt", &prompt) != B_OK || prompt == nullptr
		    || msg->FindInt32("every", &every) != B_OK || every <= 0)
			break;
		schedule::Create(fProjectDir, title, prompt, person,
		                 std::string(), every, quietFrom, quietTo, atMin);
		_FeedSchedule();
		break;
	}

	case gui::MSG_RAISE_CHAT:
		Activate(true);
		break;

	case gui::MSG_TASK_PAUSE:
		_PauseTasks(msg);
		break;

	case gui::MSG_TASK_RUN:
		_RunSelectedTasks(msg);
		break;
	case gui::MSG_TASK_DONE:
		_MarkSelectedTasks(true, msg);
		break;
	case gui::MSG_TASK_REOPEN:
		_MarkSelectedTasks(false, msg);
		break;
	case gui::MSG_TASK_DELETE:
		_DeleteSelectedTasks(msg);
		break;
	case gui::MSG_TASK_NEW: {
		const char* person = nullptr;
		if (msg->FindString("person", &person) == B_OK && person)
			_NewTaskFor(person);
		break;
	}
	case gui::MSG_TASK_FINISHED:
		_TaskFinished(msg);
		break;

	case gui::MSG_OPEN_PERSON: {
		const char* path = nullptr;
		if (msg->FindString("path", &path) == B_OK && path && path[0])
			_OpenSessionInTab(path, /*bringToFront=*/false);
		break;
	}

	case gui::MSG_PERSON_PICTURE_PICKED:
		_PersonPicturePicked(msg);
		break;

	case gui::MSG_PERSON_CLEAR_PICTURE:
		_ClearPersonPicture();
		break;

	case gui::MSG_FIND_NEXT:
		if (_Tab() != nullptr) _Tab()->FindNext(true);
		break;

	case gui::MSG_FIND_LIVE:
		// Query text changed — re-search from the top without advancing
		// past the current match.
		if (_Tab() != nullptr) {
			_Tab()->ResetFindMatch();
			_Tab()->FindNext(true);
		}
		break;

	case gui::MSG_FIND_PREV:
		if (_Tab() != nullptr) _Tab()->FindNext(false);
		break;

	case gui::MSG_FIND_CLOSE:
		if (_Tab() != nullptr) _Tab()->CloseFindBar();
		break;

	case gui::MSG_EXPORT: {
		// Nothing to export from the board tab or an empty conversation.
		ChatSession* const session = _Session();
		if (session == nullptr) break;
		if (session->Messages().empty()) {
			BAlert* alert = new BAlert("Export Transcript",
			    "There is no conversation to export yet.",
			    "OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
			alert->Go();
			break;
		}
		// Lazily create the save panel; its B_SAVE_REQUESTED reply is
		// retargeted to this window as MSG_EXPORT_SAVE.
		if (!fExportPanel) {
			// BFilePanel copies the messenger; it does not take ownership
			// of the pointer, so pass a stack object rather than leaking
			// a heap-allocated BMessenger.
			BMessenger target(this);
			fExportPanel = new BFilePanel(B_SAVE_PANEL,
			                              &target,
			                              nullptr, 0, false,
			                              new BMessage(gui::MSG_EXPORT_SAVE));
			fExportPanel->SetButtonLabel(B_DEFAULT_BUTTON, "Export");
		}
		// Suggest a filename derived from the conversation topic.
		std::string suggested = session->Topic().empty()
			? std::string("transcript") : session->Topic();
		for (char& c : suggested)
			if (c == '/' || c == ':' || c < 32) c = ' ';
		if (suggested.size() > 60) suggested.resize(60);
		suggested += ".md";
		fExportPanel->SetSaveText(suggested.c_str());
		fExportPanel->Show();
		break;
	}

	case gui::MSG_EXPORT_SAVE: {
		// B_SAVE_REQUESTED reply: directory ref + chosen "name".
		entry_ref dirRef;
		const char* name = nullptr;
		if (msg->FindRef("directory", &dirRef) == B_OK
				&& msg->FindString("name", &name) == B_OK && name) {
			BPath dir(&dirRef);
			if (dir.InitCheck() == B_OK) {
				BPath full(dir.Path(), name);
				if (_Tab() != nullptr) _Tab()->ExportTranscript(full.Path());
			}
		}
		break;
	}

	case B_SIMPLE_DATA:
	case B_REFS_RECEIVED: {
		// The working directory is no longer editable, so a dropped
		// directory has no special meaning here any more: everything
		// dropped on the window is a file drop.
		_RefsReceived(msg);
		break;
	}

	case gui::MSG_MODELS_READY: {
		// Background fetch returned — rebuild the model menu with live data.
		// The menu is on this window's own menu bar, so no cross-looper
		// lock is needed; we are already in this window's looper thread.
		if (!fModelMenu) break;
		// The model to mark. Empty with the board tab in front: the menu
		// is then rebuilt unmarked and re-synced on the next tab switch.
		const std::string current = (_Session() != nullptr)
			? _Session()->Model() : std::string();
		fModelMenu->RemoveItems(0, fModelMenu->CountItems(), true);
		bool found = false;
		const char* id   = nullptr;
		const char* name = nullptr;
		for (int32 i = 0;
		     msg->FindString("id",   i, &id)   == B_OK &&
		     msg->FindString("name", i, &name) == B_OK; ++i) {
			const std::string sid(id);
			const std::string sname(name ? name : id);
			const std::string label = (sname.empty() || sname == sid)
			    ? sid : sname + "  (" + sid + ")";
			BMessage* m = new BMessage(gui::MSG_MODEL_PICK);
			m->AddString("model", sid.c_str());
			BMenuItem* item = new BMenuItem(label.c_str(), m);
			if (sid == current) { item->SetMarked(true); found = true; }
			fModelMenu->AddItem(item);
		}
		if (!found && !current.empty()) {
			BMessage* m = new BMessage(gui::MSG_MODEL_PICK);
			m->AddString("model", current.c_str());
			BMenuItem* item = new BMenuItem(current.c_str(), m);
			item->SetMarked(true);
			fModelMenu->AddItem(item, 0);
		}
		fModelMenu->SetRadioMode(true);
		break;
	}

	case gui::MSG_MODEL_PICK: {
		const char* model = nullptr;
		if (msg->FindString("model", &model) == B_OK && model
		    && _Session() != nullptr) {
			_Session()->SetModel(model);
			_UpdateTitle();
			if (_Tab() != nullptr) _Tab()->UpdateTokenBarPrice();
		}
		break;
	}

	// ── Spinner tick ─────────────────────────────────────────────────────────

	// ── Worker → window messages ─────────────────────────────────────────────


	case gui::MSG_ABOUT: {
		// Build a native BAboutWindow with the app icon loaded from the
		// running binary via BAppFileInfo — the same pattern used by
		// MountEncrypted and other polished Haiku apps.
		BAboutWindow* about = new BAboutWindow(identity::AppName().c_str(),
		    identity::AppSignature().c_str());

		// Pull the HVIF icon that was stamped onto the binary at link time.
		// Rasterise the raw vector data to 64x64 — the fixed-size GetIcon
		// overload cannot fill a 64x64 bitmap (see WelcomeView for details).
		app_info info;
		if (be_roster->GetRunningAppInfo(be_app->Team(), &info) == B_OK) {
			BFile appFile(&info.ref, B_READ_ONLY);
			BAppFileInfo fileInfo(&appFile);
			uint8* data = nullptr;
			size_t size = 0;
			if (fileInfo.GetIcon(&data, &size) == B_OK && data != nullptr) {
				BBitmap* icon = new BBitmap(BRect(0, 0, 63, 63), B_RGBA32);
				if (BIconUtils::GetVectorIcon(data, size, icon) == B_OK)
					about->SetIcon(icon);
				else
					delete icon;
				free(data);
			}
		}

		about->SetVersion(config::kVersion);
		about->AddDescription(
		    "A native Haiku GUI for the Anthropic Claude API.");

		const char* authors[] = {
			"Daniel Benjaminsson <info@microgeni.se>",
			nullptr
		};
		about->AddAuthors(authors);
		about->AddCopyright(2025, "Microgeni AB");

		about->Show();
		break;
	}

	case gui::MSG_DIAGNOSTICS:
		_ShowDiagnostics();
		break;

	case gui::MSG_HELP_DOCS: {
		// Open the project README on GitHub in the default browser.
		const std::string url = "https://github.com/microgeni/haiku-claude-cli";
		const std::string cmd = "open " + url + " &";
		std::system(cmd.c_str());  // flawfinder: ignore
		break;
	}

	case gui::MSG_DEMO_MARKDOWN:
		if (_Tab() != nullptr) _Tab()->ShowMarkdownDemo();
		break;

	case gui::MSG_LUDICROUS: {
		// Toggle ludicrous mode and update the menu checkmark to match.
		const bool nowOn = !api::g_ludicrous_mode.load();
		api::g_ludicrous_mode.store(nowOn);
		if (fLudicrousItem) fLudicrousItem->SetMarked(nowOn);
		const std::string notice = nowOn
			? "\xE2\x9A\xA1 Ludicrous mode ON \xE2\x80\x94 all tool permissions auto-approved\n"
			: "\xE2\x9A\xA1 Ludicrous mode OFF \xE2\x80\x94 permission prompts restored\n";
		if (_Tab() != nullptr) {
			_Tab()->SetLudicrousBadge(nowOn);
			_Tab()->AppendNotice(notice);
		}
		break;
	}

	case gui::MSG_PLAN_MODE: {
		// Toggle plan mode for THIS tab's conversation only — planning in
		// one tab must not disarm the tools in another.
		ChatSession* const session = _Session();
		if (session == nullptr) break;
		const bool nowOn = !session->PlanMode();
		session->SetPlanMode(nowOn);
		if (fPlanItem)  fPlanItem->SetMarked(nowOn);
		const std::string notice = nowOn
			? "\xF0\x9F\x93\x8B Plan mode ON \xE2\x80\x94 read-only tools; Claude will propose a plan, not act\n"
			: "\xF0\x9F\x93\x8B Plan mode OFF \xE2\x80\x94 full tools restored\n";
		if (_Tab() != nullptr) {
			_Tab()->SetPlanBadge(nowOn);
			_Tab()->AppendNotice(notice);
		}
		break;
	}

	case gui::MSG_REMOTE_CONTROL:
		_ToggleRemote();
		break;

	case gui::MSG_REMOTE_APPEND:
		// The Telegram poller is per-window, so its appender targets the
		// window; the history it appends to belongs to the front tab.
		if (_Tab() != nullptr) _Tab()->AppendRemoteTurn(msg);
		break;

	// ── Tab → window notifications (docs/TABS_PLAN.md §3) ───────────────────
	case B_NODE_MONITOR:
		// Something under the session store, the role directories or the
		// board changed on disk. Coalesce — one save can produce several
		// of these.
		_ScheduleTreeRefresh();
		break;

	case gui::MSG_BENCH_STATUS:
		// A probe round finished (bench monitor thread). Rows update in
		// place; nothing else in the tree moves.
		if (fBenchMonitor && fTree != nullptr)
			fTree->SetBenches(fBenchMonitor->Snapshot());
		break;

	case gui::MSG_BENCH_REFRESH:
		if (fBenchMonitor) fBenchMonitor->Refresh();
		break;

	case gui::MSG_TREE_REFRESH:
		// The debounce timer fired. Drop it first: _RefreshSessionList()
		// re-arms the watches, and a runner still alive here would block
		// the next burst from scheduling anything.
		fRefreshRunner.reset();
		_RefreshSessionList();
		break;

	// Edit-menu clipboard actions. A menu shortcut is swallowed by the
	// window before any view sees the key, so Cmd-C typed while the input
	// has focus would otherwise copy the transcript — or nothing — instead
	// of the text being edited. Route to whichever text view has focus and
	// fall back to the transcript, which is what the menu bar means when
	// nothing is focused.
	case gui::MSG_COPY_SELECTION: {
		if (BTextView* tv = dynamic_cast<BTextView*>(CurrentFocus())) {
			int32 selStart = 0, selEnd = 0;
			tv->GetSelection(&selStart, &selEnd);
			if (selEnd > selStart) {
				tv->Copy(be_clipboard);
				break;
			}
		}
		if (_Tab() != nullptr) _Tab()->CopySelection();
		break;
	}

	case gui::MSG_SELECT_ALL:
		if (BTextView* tv = dynamic_cast<BTextView*>(CurrentFocus()))
			tv->SelectAll();
		else if (_Tab() != nullptr)
			_Tab()->SelectAllText();
		break;

	case gui::MSG_COPY_MARKDOWN:
		if (_Tab() != nullptr) _Tab()->CopyTranscriptAsMarkdown();
		break;

	case gui::MSG_PIN_SKILL: {
		const char* name = nullptr;
		bool pinned = true;
		if (msg->FindString("skill", &name) != B_OK || name == nullptr) break;
		msg->FindBool("pinned", &pinned);
		// Resolve the name in this window's project, as the menu did.
		skills::ScopedSkills scope(skills::ForProject(fProjectDir));
		if (skills::SetPinned(name, pinned) && _Tab() != nullptr) {
			_Tab()->AppendNotice(std::string(name)
				+ (pinned ? " pinned \xE2\x80\x94 it will not be collected\n"
				          : " unpinned\n"));
		}
		_RefreshSkillMenu();
		break;
	}

	case gui::MSG_TAB_STATE:		// The front tab's session changed underneath us (model, topic,
		// loaded file, turn finished). Resync everything window-scoped that
		// is derived from it.
		_SyncChromeToSession();
		break;

	case gui::MSG_TAB_SAVE:
		_SaveSession(msg);
		break;

	case gui::MSG_TAB_TURN_DONE:
		_OnTabTurnDone(msg);
		break;

	default:
		BWindow::MessageReceived(msg);
	}
}

bool ChatWindow::sAppQuitting = false;


bool ChatWindow::QuitRequested()
{
	// Every tab's session is about to be destroyed. Retire them all first,
	// all-or-nothing: a colleague's Ask running a turn in any one of them
	// holds a pointer to it on another thread, and freeing it would crash
	// that thread. Refuse the whole close instead; it succeeds a moment
	// later, once they finish. Asynchronous alert: during an app quit this
	// runs on the application thread with this window locked.
	if (fTabView != nullptr) {
		std::vector<ChatSession*> sessions;
		for (int32 i = 0; i < fTabView->CountTabs(); ++i)
			if (ChatTabView* tab = fTabView->TabAt(i))
				sessions.push_back(tab->Session());
		if (!ChatSession::RetireAll(sessions)) {
			BAlert* busy = new BAlert("Close Window",
			    "A colleague is using a conversation in this window to "
			    "answer a request.\n\nThe window cannot be closed until "
			    "they finish.", "OK", nullptr, nullptr,
			    B_WIDTH_AS_USUAL, B_INFO_ALERT);
			busy->Go(nullptr);
			return false;
		}
	}

	// Persist the layout before tearing down, dropping THIS window from
	// it: closing one window of several should remove it from what comes
	// back. When the whole application is quitting that is wrong — every
	// window is closing and all should be restored — so the app writes the
	// full layout first and sets sAppQuitting, which makes this a no-op.
	SaveAllWindowPrefs(this);

	// Persist prompt history so future GUI sessions can recall these prompts.
	// Like the per-tab prefs above, this reads the front tab, which is
	// still present on every user-initiated quit — including Cmd-W at one
	// tab, which quits with the tab in place (ClaudeTabView::_CloseTab)
	// precisely so that this and _SaveGuiPrefs have something to read.
	if (_Tab() != nullptr) _Tab()->SavePromptHistory(paths::GuiHistoryPath());

	// Stop every tab's worker, not just the front one: each tab owns a
	// session that can have a turn in flight, and each must be joined
	// before its view is destroyed.
	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			if (ChatTabView* tab = fTabView->TabAt(i))
				tab->Shutdown();
		}
	}

	// Multi-window: only quit the application when THIS is the last chat
	// window. CountWindows() includes hidden helper windows (the settings
	// dialog), so count visible ChatWindows explicitly. The window itself
	// is still in the list at this point, so a count of 1 means "last".
	int chatWindows = 0;
	for (int32 i = 0; i < be_app->CountWindows(); ++i) {
		if (dynamic_cast<ChatWindow*>(be_app->WindowAt(i)) != nullptr)
			++chatWindows;
	}
	if (chatWindows <= 1)
		be_app->PostMessage(B_QUIT_REQUESTED);

	// Tear down the settings dialog (a separate BWindow we created and
	// keep alive hidden) so its looper thread exits cleanly.
	if (fSettings && fSettings->Lock())
		fSettings->Quit();
	fSettings = nullptr;

	// Likewise the board. This is not merely tidiness: BoardWindow's
	// QuitRequested() always returns false so that closing it hides it,
	// and BApplication quits only when every window agrees to go. Left
	// alive, it would veto the shutdown we just asked for above and the
	// application would never exit.
	if (fBoardWindow && fBoardWindow->Lock())
		fBoardWindow->Quit();
	fBoardWindow = nullptr;

	// The activity feed hides on close for the same reason and so vetoes
	// shutdown the same way. Same treatment.
	if (fActivityWindow && fActivityWindow->Lock())
		fActivityWindow->Quit();
	fActivityWindow = nullptr;

	// And the reports window, which hides on close for the same reason
	// and would veto shutdown the same way.
	if (fReportsWindow && fReportsWindow->Lock())
		fReportsWindow->Quit();
	fReportsWindow = nullptr;

	// And the schedule window, which hides on close for the same reason
	// and would veto shutdown the same way.
	if (fScheduleWindow && fScheduleWindow->Lock())
		fScheduleWindow->Quit();
	fScheduleWindow = nullptr;

	// And the docs window — the same hide-on-close lifecycle.
	if (fDocsWindow && fDocsWindow->Lock())
		fDocsWindow->Quit();
	fDocsWindow = nullptr;

	// And the usage window. Its QuitRequested returns false so that
	// closing hides it, which means that left alive it would veto the
	// shutdown we just asked for and the application would never exit.
	if (fUsageWindow && fUsageWindow->Lock())
		fUsageWindow->Quit();
	fUsageWindow = nullptr;

	// Stop the timer before the tabs go: a tick delivered during teardown
	// would walk sessions that are being destroyed.
	fScheduleRunner.reset();

	// The project tree is an ordinary child view, freed with the window.

	return true;
}

// The transcript helpers and the inline thinking spinner moved to
// chat_tab_view.cpp along with the widgets they drive.

// ---------------------------------------------------------------------------
// _ProcessChunk — fenced-code-block detection
// ---------------------------------------------------------------------------



// ---------------------------------------------------------------------------
// _FlushCodeBlock — render accumulated code in a BScintillaView
// ---------------------------------------------------------------------------



// ---------------------------------------------------------------------------
// Turn lifecycle
// ---------------------------------------------------------------------------


// Rebuild Tools > Skills from the on-disk skill set. Called once when the
// menu is built and again after /learn, so a freshly authored skill shows
// up without restarting. Archived skills are listed too — the user asking
// for one by name is exactly the signal that revives it.
void ChatWindow::_RefreshSkillMenu(bool reload)
{
	if (!fSkillMenu) return;

	// Drop the previous contents (BMenu::RemoveItem transfers ownership).
	while (BMenuItem* old = fSkillMenu->RemoveItem(int32(0)))
		delete old;

	// Re-reading the disk is for when the skill SET can have changed (a
	// new one written, the collector having run). A tab switch only
	// changes which role is looking, so it rebuilds from what is already
	// loaded rather than scanning on every MSG_TAB_STATE.
	//
	// This window's project, never the process-wide default: that is
	// whichever window loaded last. With no project, the user library.
	const skills::SnapshotPtr set = reload
		? skills::Load(paths::UserSkillsDir(), skills::SkillsDirFor(fProjectDir))
		: skills::ForProject(fProjectDir);
	skills::ScopedSkills scope(set);
	const auto& all = skills::All();

	if (all.empty()) {
		BMenuItem* none = new BMenuItem("(no skills installed)", nullptr);
		none->SetEnabled(false);
		fSkillMenu->AddItem(none);
		return;
	}

	// The menu is scoped the same way the system prompt is: this tab's
	// role sees its own skills plus the shared ones. Showing everything
	// here while the prompt showed a subset would make the two disagree
	// about what this person can do.
	const std::string role = (_Session() != nullptr) ? _Session()->Role()
	                                                 : std::string();

	int shown = 0;
	for (const auto& s : all) {
		if (!skills::InScopeForRole(s, role)) continue;

		// Lifecycle state, spelled out. This matters now that a skill
		// left alone long enough is deleted: a user who cannot see that
		// something is on its way out cannot rescue it, and the first
		// they would know is its absence.
		std::string label = s.name;
		if (s.pinned)                  label = "\xF0\x9F\x93\x8C " + label; // 📌
		if (s.state == "stale")        label += "  (stale)";
		else if (s.state == "archived") label += "  (archived)";
		else if (s.state == "garbage")  label += "  (to be deleted)";
		if (!s.description.empty())
			label += "  \xE2\x80\x94  " + s.description;   // —

		BMessage* msg = new BMessage(gui::MSG_RUN_SKILL);
		msg->AddString("skill", s.name.c_str());
		fSkillMenu->AddItem(new BMenuItem(label.c_str(), msg));
		++shown;
	}

	if (shown == 0) {
		BMenuItem* none = new BMenuItem("(no skills for this role)", nullptr);
		none->SetEnabled(false);
		fSkillMenu->AddItem(none);
	}

	// Pinning is the escape hatch from automatic deletion, so it has to
	// exist somewhere a GUI user can reach — it was CLI-only (/skills
	// pin), which was survivable while nothing was ever deleted and is
	// not now. Kept in its own submenu so a click in the list above still
	// means "run this".
	fSkillMenu->AddSeparatorItem();
	BMenu* pinMenu = new BMenu("Keep (pin)");
	for (const auto& s : all) {
		if (!skills::InScopeForRole(s, role)) continue;
		BMessage* msg = new BMessage(gui::MSG_PIN_SKILL);
		msg->AddString("skill", s.name.c_str());
		msg->AddBool("pinned", !s.pinned);
		BMenuItem* item = new BMenuItem(s.name.c_str(), msg);
		item->SetMarked(s.pinned);
		pinMenu->AddItem(item);
	}
	if (pinMenu->CountItems() == 0) {
		BMenuItem* none = new BMenuItem("(nothing to pin)", nullptr);
		none->SetEnabled(false);
		pinMenu->AddItem(none);
	}
	pinMenu->SetTargetForItems(this);
	fSkillMenu->AddItem(new BMenuItem(pinMenu));

	fSkillMenu->SetTargetForItems(this);
}


// ---------------------------------------------------------------------------
// Toolbar / UI state
// ---------------------------------------------------------------------------


void ChatWindow::_UpdateTitle()
{
	// The window is the project, so the title is where "which project am
	// I in" gets answered — the job the retired per-tab accent colour was
	// going to do. Plain "Claude" when no project has been chosen yet.
	// A dev build says so, so it is never mistaken for the installed app
	// running beside it.
	const std::string leaf = paths::Leaf(fProjectDir);
	const std::string app = identity::AppName();
	if (leaf.empty())
		SetTitle(app.c_str());
	else
		SetTitle((app + ": " + leaf).c_str());
}



// ── Multi-session registration (Phase 2a) ───────────────────────────────────

// A short label for /sessions: the conversation topic when set, otherwise
// a stable "GUI session N" using the registry ID.
// Tools > Remote Control: start or stop the background Telegram poller.
// Mirrors the CLI's /remote-control toggle. Keeps the menu checkmark and
// the token-bar "📡 REMOTE" badge in sync with the actual running state.
void ChatWindow::_ToggleRemote()
{
	const bool running = fRemote && fRemote->Running();

	if (running) {
		// Stop and tear down the poller. Clear every session's borrowed
		// pointer first so a turn launched during teardown cannot mirror
		// into a dying RemoteControl. Every tab, not just the front one:
		// the pointer was lent to whichever tab was in front when remote
		// control started, and the user may have switched since — the
		// session left holding it would then mirror its next turn into
		// freed memory.
		if (fTabView != nullptr) {
			for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
				ChatTabView* const tab = fTabView->TabAt(i);
				if (tab != nullptr && tab->Session() != nullptr)
					tab->Session()->SetRemote(nullptr);
			}
		}
		fRemote->Stop();
		fRemote.reset();
		if (fRemoteItem) fRemoteItem->SetMarked(false);
		if (_Tab() != nullptr) _Tab()->SetRemoteBadge(false);
		if (_Tab() != nullptr) _Tab()->AppendNotice("\xF0\x9F\x93\xA1 Remote control OFF "
			"\xE2\x80\x94 Telegram poller stopped\n");
		return;
	}

	// Starting: the bridge is lent to a conversation, so one must be in
	// front (not the board tab).
	ChatSession* const session = _Session();
	if (session == nullptr) {
		if (fRemoteItem) fRemoteItem->SetMarked(false);
		BAlert* a = new BAlert("Remote Control", "Switch to a conversation "
			"tab first: remote control mirrors a conversation.", "OK",
			nullptr, nullptr, B_WIDTH_AS_USUAL, B_INFO_ALERT);
		a->Go(nullptr);
		return;
	}

	// Validate the telegram config first so we can give a clear
	// reason rather than silently doing nothing.
	const config::Config cfg = config::Load();
	std::string why;
	if (!telegram::RemoteControl::ConfigIsValid(cfg, &why)) {
		if (_Tab() != nullptr) _Tab()->AppendNotice("\xF0\x9F\x93\xA1 Remote control: " + why + "\n"
			"  Add a 'telegram' block to config.json with a bot_token and "
			"allowed_user_ids. See README.md.\n");
		if (fRemoteItem) fRemoteItem->SetMarked(false);
		return;
	}

	try {
		// The auth getter hands the bridge a fresh copy of our session auth
		// before each remote turn, so it piggybacks on the same credentials.
		// It runs on the bridge's thread, possibly with the board tab in
		// front, so it must survive there being no conversation.
		fRemote = std::make_unique<telegram::RemoteControl>(
			cfg,
			[this] {
				ChatSession* const s = _Session();
				return s != nullptr ? s->Auth() : config::ResolveAuth();
			},
			session->SystemPrompt());

		// Each ChatWindow registers itself as a session, so the poller must
		// NOT register a duplicate session of its own. It is purely the
		// transport here; routing is handled by the per-window registry
		// entries created in _RegisterSession().
		fRemote->SetSelfRegister(false);

		// Preflight before starting threads: catch an invalid token or a
		// 409 Conflict (another instance polling the same bot) up front, so
		// we report a clear reason instead of a badge that lies.
		std::string preflightWhy;
		if (!fRemote->Preflight(&preflightWhy)) {
			fRemote.reset();
			if (fRemoteItem) fRemoteItem->SetMarked(false);
			if (_Tab() != nullptr) _Tab()->SetRemoteBadge(false);
			if (_Tab() != nullptr) _Tab()->AppendNotice("\xF0\x9F\x93\xA1 Remote control: "
				+ preflightWhy + "\n");
			return;
		}

		if (fRemote->Start()) {
			// Give the registry a meaningful label so /sessions on the
			// phone shows the conversation topic rather than a bare ID.
			fRemote->SetSessionTitle(
				session->Topic().empty() ? std::string("GUI session") : session->Topic());
			// Share the GUI's conversation so remote turns see both sides of
			// the dialogue (mirrors the CLI). The provider snapshots the front
			// session's Messages() under its MessagesMutex(); the appender
			// posts a BMessage so the actual history mutation happens on the
			// window thread (BLooper-safe). No conversation in front (board
			// tab) means no shared history, not a crash.
			fRemote->SetSharedHistory([this]() -> nlohmann::json {
				ChatSession* const s = _Session();
				if (s == nullptr) return nlohmann::json::array();
				std::lock_guard<std::mutex> lock(s->MessagesMutex());
				return s->Messages();
			});
			BMessenger self(this);
			fRemote->SetSharedHistoryAppender(
				[self](nlohmann::json userMsg, nlohmann::json asstMsg) {
					BMessage msg(gui::MSG_REMOTE_APPEND);
					msg.AddString("user", userMsg.dump().c_str());
					msg.AddString("assistant", asstMsg.dump().c_str());
					self.SendMessage(&msg);
				});
			// The session mirrors locally-typed turns to the phone through
			// this borrowed pointer (see ChatSession::_Spawn).
			session->SetRemote(fRemote.get());
			if (fRemoteItem) fRemoteItem->SetMarked(true);
			if (_Tab() != nullptr) _Tab()->SetRemoteBadge(true);
			if (_Tab() != nullptr) _Tab()->AppendNotice("\xF0\x9F\x93\xA1 Remote control ON "
				"\xE2\x80\x94 Telegram poller started\n");
		} else {
			session->SetRemote(nullptr);
			fRemote.reset();
			if (fRemoteItem) fRemoteItem->SetMarked(false);
			if (_Tab() != nullptr) _Tab()->AppendNotice("\xF0\x9F\x93\xA1 Remote control: "
				"failed to start (already running?)\n");
		}
	} catch (const std::exception& e) {
		fRemote.reset();
		if (fRemoteItem) fRemoteItem->SetMarked(false);
		if (_Tab() != nullptr) _Tab()->AppendNotice(std::string("\xF0\x9F\x93\xA1 Remote control error: ")
			+ e.what() + "\n");
	}
}

// ---------------------------------------------------------------------------
// Tab → window notifications
// ---------------------------------------------------------------------------

// Resync every piece of window chrome that is derived from the front tab's
// session: the title, the View ▸ Input checkmark, the settings dialog fields
// and the model menu's checkmark. Sent by a tab (MSG_TAB_STATE) whenever it
// changes session state the window is showing — loading a session, finishing
// a turn, revealing the input pane.
void ChatWindow::_SyncChromeToSession()
{
	ChatSession* session = _Session();
	if (session == nullptr) return;

	_UpdateTitle();

	// Keep every tab's label in step with its own conversation topic.
	if (fTabView != nullptr)
		fTabView->RefreshTabLabels();

	// The tree marks which conversations are open and which is in front;
	// this is the cheap re-mark, not a rescan of the session store.
	_SyncTreeOpenState();

	// The identity bar, for the same reason. A person is named on the
	// session and only then saved, so the tab that created them was told
	// their identity before they had a name or a file — and SetPerson()
	// no-ops once nothing has changed, so this is cheap on every other
	// resync.
	if (_Tab() != nullptr) _Tab()->RefreshIdentity();

	// Re-assert the app-wide default on whichever session is in front. One
	// tab today; in phase 3 this is what gives a newly created or switched-to
	// tab the project directory without the window having to remember to.
	session->SetProjectDir(fProjectDir);
	session->SetAgents(_Agents());
	session->SetTeamMode(fTeamMode);

	// The input pane follows the front tab's role: a person you delegate to
	// rather than type at gets no prompt box. Applied here so it survives
	// a role change, a session load and a tab switch alike.
	_ApplyInputPolicy(_Tab());
	if (fInputItem && _Tab() != nullptr) fInputItem->SetMarked(_Tab()->InputVisible());
	// The skills menu is role-scoped, and the role belongs to the front
	// tab, so it has to follow a tab switch like the model checkmark does.
	_RefreshSkillMenu(false);
	// Copy is only meaningful with a selection; the menu says so. Checked
	// against the focused view first, for the same reason the handler
	// routes there.
	if (fCopyItem != nullptr) {
		bool canCopy = _Tab() != nullptr && _Tab()->HasSelection();
		if (BTextView* tv = dynamic_cast<BTextView*>(CurrentFocus())) {
			int32 selStart = 0, selEnd = 0;
			tv->GetSelection(&selStart, &selEnd);
			canCopy = canCopy || selEnd > selStart;
		}
		fCopyItem->SetEnabled(canCopy);
	}
	// Plan mode belongs to the session, so the checkmark follows the front
	// tab rather than a process-wide toggle.
	if (fPlanItem) fPlanItem->SetMarked(session->PlanMode());
	if (_Tab() != nullptr)      _Tab()->SetPlanBadge(session->PlanMode());

	// The model menu is on this window's own menu bar, so mark it directly.
	if (fModelMenu) {
		for (int32 i = 0; i < fModelMenu->CountItems(); ++i) {
			BMenuItem* item = fModelMenu->ItemAt(i);
			if (item)
				item->SetMarked(item->Label() != nullptr
					&& session->Model() == item->Label());
		}
	}

	// fSettings is a separate BWindow (its own looper); lock it before
	// touching its views from this thread.
	if (fSettings && fSettings->Lock()) {
		fSettings->SetValues(session->MaxTokens(),
		                     session->NotifyMinSeconds(),
		                     working_dir_for_display(session->WorkingDir(),
		                                             fProjectDir));
		fSettings->SetTeamMode(fTeamMode);
		fSettings->Unlock();
	}

	// Last: if the tab now in front has a prompt that was deferred while it
	// was in the background, hand it over. Posted, not called, so the alert
	// opens after this resync has finished rather than blocking halfway
	// through it (docs/TABS_PLAN.md §13.4a).
	if (ChatTabView* const front = _Tab()) {
		if (session->IsAwaitingInput() && !session->PendingPrompt().IsEmpty())
			BMessenger(front).SendMessage(gui::MSG_PRESENT_PROMPT);
	}
}


// The window-scoped tail of a finished turn. The tab has already committed
// the history and updated its own transcript; what is left is chrome — the
// skill menu, the session browser, and the desktop notification.
//
// The facts travel in the message rather than being re-read from the front
// tab: with several tabs open, a background tab can finish while another is
// in front, and the notification must describe the tab that actually
// finished (docs/TABS_PLAN.md §6.3).
void ChatWindow::_OnTabTurnDone(const BMessage* msg)
{
	int32 tools   = 0;
	int32 seconds = 0;
	int32 minSec  = 0;
	bool  learn   = false;
	bool  notify  = true;
	const char* preview = nullptr;
	msg->FindInt32("tools",   &tools);
	msg->FindInt32("seconds", &seconds);
	msg->FindInt32("minsec",  &minSec);
	msg->FindBool("learn",    &learn);
	msg->FindBool("notify",   &notify);
	msg->FindString("preview", &preview);

	// Any turn may now have written a SKILL.md, not just a /learn one:
	// skills are created automatically when something worth repeating is
	// finished. The rescan that makes a freshly written skill appear is in
	// _RefreshSessionList() just below, which reloads this project's skills
	// and rebuilds the menu on every tree refresh — node-monitor ones
	// included — so it is not repeated here.
	(void)learn;

	// Keep the project tree current: the title or turn count may have
	// changed, or this may be a brand-new session file that should now
	// appear under Today.
	_RefreshSessionList();

	// Desktop notification — fire for longer turns so the user knows the
	// result is ready even while focused elsewhere. Short, tool-free turns
	// in the active window stay silent to avoid noise.
	const bool longTurn = seconds >= minSec;
	const bool hadTools = tools > 0;
	if (!notify || !(longTurn || hadTools || !IsActive()))
		return;

	BNotification notification(B_INFORMATION_NOTIFICATION);
	notification.SetGroup("Claude");
	notification.SetMessageID("claude-response");   // replaces the previous

	if (hadTools) {
		std::string title = "Done \xE2\x80\x94 ";   // em dash
		title += std::to_string(tools);
		title += (tools == 1) ? " tool run" : " tools run";
		title += " (" + std::to_string(seconds) + "s)";
		notification.SetTitle(title.c_str());
	} else {
		std::string title = "Response ready";
		if (longTurn)
			title += " (" + std::to_string(seconds) + "s)";
		notification.SetTitle(title.c_str());
	}

	if (preview != nullptr && preview[0] != '\0')
		notification.SetContent(preview);

	notification.Send();
}


// Adopt an app-wide default working directory: remember it, show it on the
// menu item so the menu answers "where do new tabs start?", and push it into
// the current session. Sessions with their own explicit working directory are
// unaffected — ChatSession::EffectiveWorkingDir() prefers theirs.
// Open a new tab in this window.
//
// It inherits the current tab's working directory (docs/TABS_PLAN.md §12.1):
// several conversations about one project is the common case, so a window
// stays single-project unless a tab is deliberately re-pointed. The
// inherited value is the RESOLVED one, so a tab that was implicitly on the
// project directory hands on a concrete path rather than an empty string a
// later project-directory change would silently redirect.
void ChatWindow::_NewTab()
{
	if (fTabView == nullptr) return;

	// Inherit from the front tab when there is one. There may not be: if
	// the card view has lost its visible item there is no front tab to copy
	// from, and refusing to open a tab at that point would leave the window
	// stuck. Fall back to this window's own defaults instead.
	ChatSession* const current = _Session();

	std::unique_ptr<ChatSession> session;
	if (current != nullptr) {
		// Model, limits and system prompt come from the front tab; the
		// working directory does not. A session's working dir is an
		// explicit override (empty = the project root, see
		// EffectiveWorkingDir), and copying the front tab's RESOLVED
		// directory here turned an override on one tab into the default
		// for every tab opened after it — new people in a Webpositive2
		// window kept starting in the directory some earlier tab had
		// been pointed at. The window is the project: a new conversation
		// works in the project unless told otherwise. Only a window with
		// no project has nothing better than the front tab's choice.
		session = std::make_unique<ChatSession>(
			current->Auth(), current->Model(), current->MaxTokens(),
			current->SystemPrompt(),
			fProjectDir.empty() ? current->EffectiveWorkingDir() : std::string());
		session->SetNotifyMinSeconds(current->NotifyMinSeconds());
	} else {
		const config::Config cfg = config::Load();
		session = std::make_unique<ChatSession>(
			config::ResolveAuth(),
			config::ResolveModel(std::string(), fProjectDefaultModel, cfg.model, std::string()),
			cfg.max_tokens, cfg.system, fProjectDir);
	}
	session->SetProjectDir(fProjectDir);
	session->SetAgents(_Agents());
	session->SetTeamMode(fTeamMode);

	ChatTabView* tab = new ChatTabView(fStyler);
	tab->AdoptSession(std::move(session));

	// Register BEFORE the tab is added: anything derived from the session
	// on the way in should see a fully-formed session, not one whose
	// registry id is still 0.
	if (tab->Session() != nullptr)
		tab->Session()->Register();

	// AddTab attaches the view, which is where the session's sink target
	// becomes this tab (ChatTabView::AttachedToWindow) — so the new tab
	// streams into itself, not into whichever tab was in front.
	GTab* gtab = fTabView->AddTab(tab->TabLabel().c_str(), tab);
	if (gtab != nullptr) {
		fTabView->SelectTab(gtab);
		// Scroll the strip so the new tab is actually visible. Once the
		// tabs overflow the strip TabsContainer starts scrolling them
		// (fTabShift), and selecting a tab does NOT bring it into view on
		// its own — the tab exists, correctly labelled, but is drawn
		// outside the visible run, which reads as an empty unlabelled slot
		// where the new tab should be.
		fTabView->EnsureSelectedIsDisplayed();
	}
	_SyncChromeToSession();
	tab->FocusInput();
}


void ChatWindow::_SetProjectDir(const std::string& dir)
{
	// Kept so the tabs can tell an inherited working directory from a
	// deliberate one: an override that merely echoed the OLD project root
	// was following the project in all but name.
	const std::string previous = fProjectDir;
	fProjectDir = dir;
	// The roles are a property of the project, so the cached snapshot is
	// now for the wrong one. Drop it before anything below re-stamps it
	// onto the tabs; _Agents() reloads on next use.
	fAgents.reset();

	// Remember it for File ▸ Open Recent. Done here rather than at the
	// picker so every route to a project — the picker, Open Recent, a
	// restored window — keeps the list current.
	if (!dir.empty()) {
		guiprefs::NoteRecentProject(dir);
		_RefreshRecentMenu();
	}
	// The project default model travels with the directory, so it is
	// re-read here rather than cached anywhere else. Per (b) in the plan it
	// only seeds NEW sessions: changing the project mid-window does not
	// retarget the tabs already open.
	fProjectDefaultModel = config::ReadProjectDefaultModel(fProjectDir);

	if (fProjectDirItem != nullptr) {
		std::string label = "Project Directory" B_UTF8_ELLIPSIS;
		// Show the trailing component; the full path is often too wide
		// for a menu and the leaf is what identifies the project.
		const std::string leaf = paths::Leaf(fProjectDir);
		if (!leaf.empty())
			label += "  (" + leaf + ")";
		fProjectDirItem->SetLabel(label.c_str());
	}
	_UpdateTitle();

	// A window is one project, so every tab in it follows — not just the
	// one in front. A background tab that auto-saves after this must file
	// its session under the new project, not the old one.
	//
	// The working path follows too. A session's working directory is an
	// explicit override and empty means "the project root"
	// (ChatSession::EffectiveWorkingDir), so an override equal to the
	// previous root was inherited in all but name: clear it and the tab
	// moves to the new project. A tab deliberately pointed somewhere else
	// keeps its directory.
	auto follow = [&](ChatSession* session) {
		session->SetProjectDir(fProjectDir);
		session->SetTeamMode(fTeamMode);
		if (!previous.empty() && session->WorkingDir() == previous)
			session->SetWorkingDir(std::string());
		session->SetAgents(_Agents());
	};

	if (fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			ChatTabView* tab = fTabView->TabAt(i);
			if (tab != nullptr && tab->Session() != nullptr)
				follow(tab->Session());
		}
	} else if (ChatSession* session = _Session()) {
		follow(session);
	}

	// Settings may be open, still showing the previous project in the
	// working-directory field. That text is what gets written back when the
	// dialog closes, so refresh it here: otherwise closing a dialog that
	// was open across a project change would pin the tab to the project it
	// just left. The project section is re-read for the same reason.
	if (fSettings != nullptr && fSettings->Lock()) {
		if (ChatSession* session = _Session()) {
			fSettings->SetValues(session->MaxTokens(),
			                     session->NotifyMinSeconds(),
			                     working_dir_for_display(session->WorkingDir(),
			                                             fProjectDir));
		}
		fSettings->SetProject(fProjectDir, fProjectDefaultModel, _ModelIds());
		fSettings->Unlock();
	}

	// The session browser is per-project, so its contents follow this.
	_RefreshSessionList();
}


// Persist one tab's session: the one named in the message, or the front
// tab when called without one. The pointer is checked against the live
// tabs rather than trusted — a tab can be closed between posting and
// delivery, and a save on a dead view is a use-after-free. A tab that
// has since moved to another window is that window's to save; it is
// simply not found here.
void ChatWindow::_SaveSession(const BMessage* msg)
{
	ChatTabView* target = nullptr;
	void* p = nullptr;
	if (msg != nullptr && msg->FindPointer("view", &p) == B_OK && p != nullptr
	    && fTabView != nullptr) {
		for (int32 i = 0; i < fTabView->CountTabs(); ++i) {
			if (fTabView->TabAt(i) == p) {
				target = static_cast<ChatTabView*>(p);
				break;
			}
		}
		if (target == nullptr) return;
	}
	ChatSession* session = target != nullptr ? target->Session() : _Session();
	if (session != nullptr) session->Save();
}


// Find in conversation (_ToggleFindBar / _FindNext) moved to
// chat_window_find.cpp.

// ---------------------------------------------------------------------------
// Font zoom (Cmd +/-/0)
// ---------------------------------------------------------------------------



// Session sidebar methods (_ToggleSessionList / _RefreshSessionList /
// _LoadSelectedSession / _DeleteSelectedSession / _RenameSelectedSession)
// moved to chat_window_sessions.cpp.
// GUI preferences (_LoadGuiPrefs / _SaveGuiPrefs) moved to
// chat_window_prefs.cpp.


void ChatWindow::_RefsReceived(BMessage* msg)
{
	// Handle files dropped onto the window or passed via B_REFS_RECEIVED.
	// Each file's text content is inserted into the input as a fenced
	// code block so the user can ask Claude about it.
	entry_ref ref;
	for (int32 i = 0; msg->FindRef("refs", i, &ref) == B_OK; ++i) {
		BEntry entry(&ref);
		BPath  path;
		if (entry.GetPath(&path) == B_OK)
			if (_Tab() != nullptr) _Tab()->InsertFileContent(path.Path());
	}
}

// Show or hide a tab's input pane according to its role. See the
// declaration in chat_window.h for why this exists.
void ChatWindow::_ApplyInputPolicy(ChatTabView* tab)
{
	if (tab == nullptr) return;
	// A tab the user has taken charge of is theirs, not the policy's.
	if (tab->InputOverridden()) return;

	ChatSession* const session = tab->Session();
	if (session == nullptr) return;

	const std::string role = session->Role();
	// No role at all is the ordinary Claude conversation — the one you are
	// always meant to be able to type into, so it is never hidden. This is
	// also what keeps a window with no project, and so no roles, behaving
	// exactly as it did before.
	if (role.empty()) {
		tab->SetInputVisible(true);
		return;
	}

	const agents::RegistryPtr registry = _Agents();
	const agents::Agent* const agent =
		registry ? registry->Find(role) : nullptr;
	// An unknown role — a session carrying a role whose file has since gone
	// — is treated as typeable rather than silently muted: losing a role
	// file should not cost the user the ability to speak in that
	// conversation.
	tab->SetInputVisible(agent == nullptr || agent->acceptsInput);
}


void ChatWindow::_ShowDiagnostics()
{
	ChatSession* const session = _Session();
	const std::string report = diagnostics::BuildReport(
		session != nullptr ? session->Model() : std::string("(board tab)"),
		session != nullptr ? session->WorkingDir() : fProjectDir,
		config::kVersion);

	// A simple read-only text window. Created detached (its own looper)
	// like the About box, so it doesn't block the chat window.
	BRect frame(0, 0, gui::ScalePx(520), gui::ScalePx(420));
	BWindow* win = new BWindow(frame, "Diagnostics",
		B_TITLED_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
		B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE);

	BTextView* text = new BTextView("diagtext", B_WILL_DRAW);
	text->MakeEditable(false);
	text->SetStylable(false);
	text->SetWordWrap(false);
	text->SetInsets(gui::ScalePx(8), gui::ScalePx(8),
	                gui::ScalePx(8), gui::ScalePx(8));
	text->SetFontAndColor(be_fixed_font);
	text->SetText(report.c_str());

	BScrollView* scroll = new BScrollView("diagscroll", text,
		0, true, true, B_FANCY_BORDER);

	BLayoutBuilder::Group<>(win, B_VERTICAL, 0)
		.Add(scroll)
	.End();

	win->ResizeTo(gui::ScalePx(520), gui::ScalePx(420));
	win->CenterOnScreen();
	win->Show();
}


