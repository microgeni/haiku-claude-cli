#ifndef HAIKU_CLAUDE_CLI_GUI_WIDGETS_H
#define HAIKU_CLAUDE_CLI_GUI_WIDGETS_H

#include <GroupView.h>
#include <TextControl.h>
#include <TextView.h>
#include <cstddef>
#include <string>
#include <vector>

#include <Button.h>
#include <ListItem.h>
#include <ListView.h>
#include <Slider.h>
#include <StringView.h>
#include <TextControl.h>
#include <Window.h>

// gui_widgets — small, self-contained BeAPI helper widgets used by the
// chat window. Each communicates with the owning window only through the
// shared gui::MSG_* codes (gui_messages.h) or a BHandler* target, never by
// holding a ChatWindow pointer, so they live in their own translation unit.

// ChoiceModal — a modal window presenting one button per option, used when
// there are more than three choices (BAlert caps at three buttons). Runs a
// nested wait via a semaphore so the caller blocks until the user picks.
// Go() returns the 0-based chosen index, or -1 if closed without a pick.
class ChoiceModal : public BWindow {
public:
	ChoiceModal(const std::string& prompt,
	            const std::vector<std::string>& options);
	~ChoiceModal() override;

	void MessageReceived(BMessage* msg) override;
	bool QuitRequested() override;

	// Show the window and block until a choice is made or it is closed.
	int Go();

private:
	// Release the wait semaphore exactly once, however the modal ends.
	void _Finish();

	sem_id fDoneSem;
	int    fResult   = -1;
	bool   fFinished = false;
};

// RenameModal — a small modal prompt with a single text field. Go()
// returns the entered text, or empty on cancel.
//
// The window title, label, and confirm-button text are configurable so
// the same widget serves any one-line prompt; the defaults keep the
// original "rename a saved session" behaviour for existing callers.
class RenameModal : public BWindow {
public:
	explicit RenameModal(const std::string& current,
	                     const char* title      = "Rename Session",
	                     const char* label      = nullptr,
	                     const char* okLabel    = "Rename",
	                     float       widthPx    = 320.0f);
	~RenameModal() override;

	void Show() override;
	void MessageReceived(BMessage* msg) override;
	bool QuitRequested() override;

	// Show modally and return the entered text (empty = cancelled, or an
	// empty field — use the `accepted` out-param to tell them apart).
	//
	// Go() destroys the window before returning, so an Accepted() getter
	// would be a use-after-free. Callers that care take the out-param.
	std::string Go(bool* accepted = nullptr);

private:
	void _Finish();

	BTextControl* fField    = nullptr;
	sem_id        fDoneSem;
	std::string   fResult;
	bool          fFinished = false;
	bool          fAccepted = false;
};

// NotifySlider — slider for the notification delay. Snaps to 10-second
// steps and shows a plain-English label ("Notify is disabled" / "Notify
// after 30s") that updates live as the thumb moves.
class NotifySlider : public BSlider {
public:
	NotifySlider(const char* name, const char* label, BMessage* message,
	             int32 minValue, int32 maxValue);

	// Attach a left-aligned label that mirrors the slider value.
	void SetValueLabel(BStringView* label);

	// Round every value change to the nearest 10 seconds.
	void SetValue(int32 value) override;

	// Suppress the slider's built-in right-aligned value text.
	const char* UpdateText() const override;

	// Render a notify delay (seconds) as a friendly phrase.
	static void FormatNotifyDelay(int32 seconds, char* out, size_t outSize);

private:
	void _UpdateLabel();
	BStringView* fLabel = nullptr;
};

// glyph — the small drawn marks that stand for one of the project's own
// views. Shared rather than per-widget so a view wears the same face
// wherever it appears: the sidebar row and the tab that row opens read as
// one thing. Both are drawn procedurally into whatever square they are
// given, so nothing ships as an asset and they stay crisp at any size.
// A one-row find bar for a read-only BTextView — the Docs and Reports
// reading panes, where a 2000-line roadmap without Cmd-F was the wrong
// view to be the one lacking search. Typing jumps to the first match
// (case-insensitive), Enter advances and wraps, the button does what
// Enter does, and Toggle() shows-and-focuses or hides. Deliberately not
// the chat's find bar: that one is welded to the transcript's streaming
// state; this one needs nothing but a target view.
class TextFindBar : public BGroupView {
public:
	explicit TextFindBar(BTextView* target);

	// Show and focus, or hide and drop the highlight. Cmd-F both ways.
	void Toggle();

	void AttachedToWindow() override;
	void MessageReceived(BMessage* msg) override;

private:
	// Find the next match at or after `from`; selects and scrolls.
	void _Find(int32 from);

	BTextView*    fTarget;
	BTextControl* fQuery = nullptr;
};

namespace glyph {

// Three columns of differing depth in a rounded tile — the usual
// shorthand for a kanban board, and legible at tree-row size because it
// is three rectangles rather than any kind of detail.
void DrawBoard(BView* view, BRect rect);

// Dotted lines of differing length in a rounded tile: entries in a feed.
void DrawActivity(BView* view, BRect rect);

// A page with a folded corner and ruled lines: a written document, which
// is what a report is. Deliberately unlike the feed's mark — the two sit
// next to each other in the sidebar and must not be read as the same
// thing at a glance.
void DrawReports(BView* view, BRect rect);

// A clock face in a rounded tile: work that happens at a time rather than
// on request. Deliberately the only round mark of the four, so it is told
// apart from the board, the feed and the reports at a glance and at
// tree-row size, where their rectangles all read alike.
void DrawSchedule(BView* view, BRect rect);

// An open book: two facing pages over a centre spine. Distinct from the
// reports' single folded sheet — the two are both "written things" and
// sit near each other, so the book shape is what tells documentation
// from a report at tree-row size.
void DrawDocs(BView* view, BRect rect);

// Two stacked meters, each a track with part of it filled: an allowance
// partly spent. The bars are HORIZONTAL where the board's columns are
// vertical, and solid where the feed's lines are dotted, which is what
// keeps the three apart at tree-row size — and the partly-filled track
// is the same shape the view itself draws, so the mark and the thing it
// opens read as one.
void DrawUsage(BView* view, BRect rect);

} // namespace glyph

#endif // HAIKU_CLAUDE_CLI_GUI_WIDGETS_H
