#ifndef HAIKU_CLAUDE_CLI_USAGE_VIEW_H
#define HAIKU_CLAUDE_CLI_USAGE_VIEW_H

#include <memory>
#include <string>

#include <Messenger.h>
#include <View.h>
#include <Window.h>

#include "usage.h"

class BMessageRunner;

// The Usage view: how much of the account's allowance is gone.
//
// A gauge, not a workspace. It answers one question — "how close am I to
// being cut off, and when does that reset" — and deliberately does
// nothing else. Nothing here sends a request, so showing it is free.
//
// It reports the ACCOUNT's limits as Anthropic states them (usage.h,
// parsed from response headers), not our own token tallies (stats.h).
// Where the two could appear to contradict each other, the limits win
// the top of the view: they are the thing with a consequence.
//
// Two facts about the data shape the UI and are not incidental:
//
//   - There is NO DATA until this process has made a request. A freshly
//     launched app must say so rather than draw 0%, which would read as
//     "nothing used" — the opposite of "unknown" and the more dangerous
//     of the two to believe.
//   - The numbers only change when a turn completes, but the "resets in"
//     countdown changes continuously. Hence the periodic refresh: it is
//     for the clock, not the quota.
//
// Hosted either by UsageWindow or as a tab in ChatWindow, the same split
// as the board and the reports view, and for the same reasons.
namespace usage_ui {

// Our own per-session accounting, shown below the account limits as
// context. Supplied by the host (ChatWindow knows the live session); the
// view never derives it, so a tab and a window showing the same session
// cannot disagree.
struct SessionSummary {
	bool        valid = false;
	std::string model;
	int         turns = 0;
	long long   inputTokens = 0;
	long long   outputTokens = 0;
	double      estCost = 0.0;
};

class UsageView : public BView {
public:
	explicit UsageView(const BMessenger& target);
	~UsageView() override;

	void AttachedToWindow() override;
	void DetachedFromWindow() override;
	void Draw(BRect updateRect) override;
	void MessageReceived(BMessage* msg) override;
	void GetPreferredSize(float* width, float* height) override;

	// Re-read the header cache and redraw. Cheap and side-effect free, so
	// a host may call it as often as it likes — after every turn, say.
	void Refresh();

	// Replace the session context block.
	void SetSessionSummary(const SessionSummary& summary);

	void SetProjectName(const std::string& name);

	const std::string& Title() const { return fTitle; }
	const std::string& TabLabel() const { return fTabLabel; }

	// Cmd +/− while this view is in front, the chat's steps exactly
	// (5% per step, 60%–250%, 0 = reset).
	void  Zoom(int delta);
	float ZoomFactor() const { return fZoom; }
	void  SetZoomFactor(float factor);

private:
	// Draw one window's label, bar and reset line. Returns the y of the
	// next free row.
	float _DrawWindow(const usage::Window& w, float top, float width);
	// Draw the "no data yet" / "wrong header family" explanation.
	float _DrawEmptyState(float top, float width);
	// Draw our own session tally under the limits.
	float _DrawSessionBlock(float top, float width);
	// Height of one text row at the current zoom.
	float _RowHeight() const;
	// The font to draw body text with, zoom applied.
	BFont _BodyFont() const;
	void  _UpdateTitle();

	BMessenger      fTarget;
	usage::Snapshot fSnapshot;
	SessionSummary  fSession;
	std::string     fProjectName;
	float           fZoom = 1.0f;
	std::string     fTitle;
	std::string     fTabLabel;
	// Keeps the "resets in" countdown honest; see the class comment.
	std::unique_ptr<BMessageRunner> fRunner;
};

// A window with nothing in it but a UsageView, for watching beside a
// conversation. Hides on close; ChatWindow::QuitRequested quits it.
class UsageWindow : public BWindow {
public:
	UsageWindow(BRect frame, const BMessenger& target);

	void Refresh();
	void SetSessionSummary(const SessionSummary& summary);
	void SetProjectName(const std::string& name);
	void SetZoomFactor(float factor);

	void MessageReceived(BMessage* msg) override;
	bool QuitRequested() override;

private:
	BMessenger fTarget;
	UsageView* fUsage = nullptr;   // owned by the view hierarchy
};

} // namespace usage_ui

#endif // HAIKU_CLAUDE_CLI_USAGE_VIEW_H
