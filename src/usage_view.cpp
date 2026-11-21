#include "usage_view.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include <ControlLook.h>
#include <Font.h>
#include <GroupLayout.h>
#include <LayoutBuilder.h>
#include <MessageRunner.h>
#include <String.h>

#include "gui_messages.h"
#include "gui_scale.h"

namespace usage_ui {

namespace {

// Keeps the "resets in" countdown honest. The quota itself only moves
// when a turn completes, so this interval is chosen for the clock: a
// countdown shown in minutes must not be more than a minute stale.
constexpr bigtime_t kTickInterval = 30 * 1000000LL;
constexpr uint32    kMsgUsageTick = 'usTk';

// Zoom limits, matching the chat view's steps exactly so Cmd +/- feels
// the same wherever the user presses it.
constexpr float kZoomMin  = 0.60f;
constexpr float kZoomMax  = 2.50f;
constexpr float kZoomStep = 0.05f;

// Utilization thresholds for the bar colour, matching TokenBar so a
// colour means the same thing everywhere in the app.
constexpr double kAmberAt = 0.60;
constexpr double kRedAt   = 0.85;

rgb_color BarColorFor(double utilization)
{
	if (utilization < kAmberAt) return rgb_color {  80, 200, 120, 255 };
	if (utilization < kRedAt)   return rgb_color { 230, 170,  50, 255 };
	return rgb_color { 220,  60,  60, 255 };
}

// Thousands separators, so the difference between 66,000 and 660,000
// tokens is legible at a glance rather than a digit-counting exercise.
std::string Thousands(long long n)
{
	if (n < 0) return "-" + Thousands(-n);
	std::string s = std::to_string(n);
	for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3)
		s.insert(static_cast<size_t>(i), ",");
	return s;
}

} // namespace


// ===========================================================================
// UsageView
// ===========================================================================

UsageView::UsageView(const BMessenger& target)
	: BView("usage", B_WILL_DRAW | B_FRAME_EVENTS),
	  fTarget(target)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	SetLowUIColor(B_PANEL_BACKGROUND_COLOR);
	_UpdateTitle();
	Refresh();
}


UsageView::~UsageView() = default;


void UsageView::AttachedToWindow()
{
	BView::AttachedToWindow();
	// The runner needs a messenger to this view, which is only valid once
	// the view belongs to a looper — hence here and not the constructor.
	fRunner.reset(new BMessageRunner(BMessenger(this),
		new BMessage(kMsgUsageTick), kTickInterval));
	Refresh();
}


void UsageView::DetachedFromWindow()
{
	// Stop the clock with the view. A runner outliving its target would
	// post into a dead looper.
	fRunner.reset();
	BView::DetachedFromWindow();
}


void UsageView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case kMsgUsageTick:
			Refresh();
			break;
		default:
			BView::MessageReceived(msg);
			break;
	}
}


void UsageView::Refresh()
{
	fSnapshot = usage::Current();
	_UpdateTitle();
	if (LockLooperWithTimeout(0) == B_OK) {
		Invalidate();
		UnlockLooper();
	} else {
		Invalidate();
	}
}


void UsageView::SetSessionSummary(const SessionSummary& summary)
{
	fSession = summary;
	Invalidate();
}


void UsageView::SetProjectName(const std::string& name)
{
	fProjectName = name;
	_UpdateTitle();
}


void UsageView::_UpdateTitle()
{
	fTabLabel = "Usage";
	// Lead the title with the binding window's percentage: it is the one
	// number worth seeing without opening the view.
	const usage::Window* binding = fSnapshot.Binding();
	if (binding != nullptr) {
		char buf[64];
		std::snprintf(buf, sizeof(buf), "Usage — %d%% used", binding->Percent());
		fTitle = buf;
	} else {
		fTitle = "Usage";
	}
	if (!fProjectName.empty())
		fTitle += " — " + fProjectName;
}


float UsageView::_RowHeight() const
{
	BFont f = _BodyFont();
	font_height fh;
	f.GetHeight(&fh);
	return std::ceil(fh.ascent + fh.descent + fh.leading);
}


BFont UsageView::_BodyFont() const
{
	BFont f(be_plain_font);
	f.SetSize(be_plain_font->Size() * fZoom);
	return f;
}


void UsageView::Zoom(int delta)
{
	if (delta == 0) {
		SetZoomFactor(1.0f);
		return;
	}
	SetZoomFactor(fZoom + static_cast<float>(delta) * kZoomStep);
}


void UsageView::SetZoomFactor(float factor)
{
	fZoom = std::max(kZoomMin, std::min(kZoomMax, factor));
	InvalidateLayout();
	Invalidate();
}


void UsageView::GetPreferredSize(float* width, float* height)
{
	const float row = _RowHeight();
	const float pad = gui::ScalePx(12.0f);
	// Three rows per window (label, bar, reset) plus the session block
	// and the padding between sections.
	const int windows = fSnapshot.hasData
		? static_cast<int>(fSnapshot.windows.size()) : 2;
	const float content = pad
		+ static_cast<float>(windows) * (row * 2.0f + gui::ScalePx(14.0f) + pad)
		+ row * 4.0f + pad * 2.0f;

	if (width != nullptr)  *width  = gui::ScalePx(360.0f);
	if (height != nullptr) *height = content;
}


void UsageView::Draw(BRect updateRect)
{
	BView::Draw(updateRect);

	BRect r = Bounds();
	const float pad   = gui::ScalePx(12.0f);
	const float width = r.Width() - pad * 2.0f;
	float y = r.top + pad;

	BFont body = _BodyFont();
	SetFont(&body);

	if (!fSnapshot.hasData) {
		y = _DrawEmptyState(y, width);
	} else {
		for (const usage::Window& w : fSnapshot.windows)
			y = _DrawWindow(w, y, width);

		if (!fSnapshot.representativeClaim.empty()) {
			SetFont(&body);
			SetHighColor(tint_color(ui_color(B_PANEL_TEXT_COLOR),
				B_LIGHTEN_1_TINT));
			font_height fh;
			body.GetHeight(&fh);
			MovePenTo(r.left + pad, y + fh.ascent);
			DrawString(("Binding window: "
				+ fSnapshot.representativeClaim).c_str());
			y += _RowHeight() + pad;
		}
	}

	_DrawSessionBlock(y, width);
}


float UsageView::_DrawEmptyState(float top, float width)
{
	BRect r = Bounds();
	const float pad = gui::ScalePx(12.0f);
	BFont body = _BodyFont();
	font_height fh;
	body.GetHeight(&fh);

	BFont bold(be_bold_font);
	bold.SetSize(be_bold_font->Size() * fZoom);
	SetFont(&bold);
	SetHighColor(ui_color(B_PANEL_TEXT_COLOR));
	MovePenTo(r.left + pad, top + fh.ascent);
	DrawString("No usage data yet");
	float y = top + _RowHeight() + gui::ScalePx(4.0f);

	// Say WHICH empty state this is. One of them fixes itself after the
	// next message; the other never will, and telling the user to "make a
	// request first" when they are on an API key would be a wild goose
	// chase.
	const char* explanation = fSnapshot.hasClassicOnly
		? "This account reports per-minute API rate limits rather than "
		  "subscription usage windows, so there is nothing to show here."
		: "Usage is read from the headers Anthropic returns with each "
		  "reply. Send a message and it will appear.";

	SetFont(&body);
	SetHighColor(tint_color(ui_color(B_PANEL_TEXT_COLOR), B_LIGHTEN_1_TINT));

	// Hand-wrapped: a BTextView would bring a scroller and a selection
	// model for two sentences.
	BString text(explanation);
	BString line;
	while (text.Length() > 0) {
		int32 brk = text.Length();
		while (brk > 0 && body.StringWidth(text.String(), brk) > width) {
			const int32 space = text.FindLast(' ', brk - 1);
			if (space <= 0) break;
			brk = space;
		}
		text.CopyInto(line, 0, brk);
		MovePenTo(r.left + pad, y + fh.ascent);
		DrawString(line.String());
		y += _RowHeight();
		text.Remove(0, brk);
		text.Trim();
	}

	return y + pad;
}


float UsageView::_DrawWindow(const usage::Window& w, float top, float width)
{
	BRect r = Bounds();
	const float pad     = gui::ScalePx(12.0f);
	const float barH    = gui::ScalePx(14.0f);
	const float row     = _RowHeight();

	BFont body = _BodyFont();
	font_height fh;
	body.GetHeight(&fh);

	// Label, bold, with the percentage right-aligned on the same row so
	// the eye can read "what" and "how much" without travelling.
	BFont bold(be_bold_font);
	bold.SetSize(be_bold_font->Size() * fZoom);
	SetFont(&bold);
	SetHighColor(ui_color(B_PANEL_TEXT_COLOR));
	MovePenTo(r.left + pad, top + fh.ascent);
	DrawString(w.label.c_str());

	char pctBuf[32];
	std::snprintf(pctBuf, sizeof(pctBuf), "%d%% used", w.Percent());
	const float pctW = bold.StringWidth(pctBuf);
	MovePenTo(r.left + pad + width - pctW, top + fh.ascent);
	DrawString(pctBuf);

	float y = top + row + gui::ScalePx(4.0f);

	// Bar: track then fill.
	BRect track(r.left + pad, y, r.left + pad + width, y + barH);
	SetHighColor(tint_color(ui_color(B_PANEL_BACKGROUND_COLOR),
		B_DARKEN_2_TINT));
	FillRect(track);

	BRect fill = track;
	fill.right = track.left + static_cast<float>(
		track.Width() * w.utilization);
	if (fill.right > track.left) {
		SetHighColor(BarColorFor(w.utilization));
		FillRect(fill);
	}

	be_control_look->DrawBorder(this, track, track,
		ui_color(B_PANEL_BACKGROUND_COLOR), B_PLAIN_BORDER);

	y += barH + gui::ScalePx(4.0f);

	// Reset line. Omitted entirely when the header was absent — better a
	// missing row than a confidently wrong time.
	const std::string reset = usage::FormatReset(w.resetAt);
	if (!reset.empty()) {
		const std::string left = usage::FormatRemaining(w.resetAt);
		std::string line = "Resets " + reset;
		if (!left.empty())
			line += "  (in " + left + ")";
		SetFont(&body);
		SetHighColor(tint_color(ui_color(B_PANEL_TEXT_COLOR),
			B_LIGHTEN_1_TINT));
		MovePenTo(r.left + pad, y + fh.ascent);
		DrawString(line.c_str());
		y += row;
	}

	return y + pad;
}


float UsageView::_DrawSessionBlock(float top, float width)
{
	if (!fSession.valid)
		return top;

	BRect r = Bounds();
	const float pad = gui::ScalePx(12.0f);
	BFont body = _BodyFont();
	font_height fh;
	body.GetHeight(&fh);

	// A rule, to make plain that what follows is ours and not Anthropic's.
	SetHighColor(tint_color(ui_color(B_PANEL_BACKGROUND_COLOR),
		B_DARKEN_2_TINT));
	StrokeLine(BPoint(r.left + pad, top), BPoint(r.left + pad + width, top));
	float y = top + pad;

	BFont bold(be_bold_font);
	bold.SetSize(be_bold_font->Size() * fZoom);
	SetFont(&bold);
	SetHighColor(ui_color(B_PANEL_TEXT_COLOR));
	MovePenTo(r.left + pad, y + fh.ascent);
	DrawString("This session");
	y += _RowHeight() + gui::ScalePx(2.0f);

	SetFont(&body);
	SetHighColor(tint_color(ui_color(B_PANEL_TEXT_COLOR), B_LIGHTEN_1_TINT));

	char buf[256];
	std::snprintf(buf, sizeof(buf), "%s — %d turn%s",
		fSession.model.c_str(), fSession.turns,
		fSession.turns == 1 ? "" : "s");
	MovePenTo(r.left + pad, y + fh.ascent);
	DrawString(buf);
	y += _RowHeight();

	std::snprintf(buf, sizeof(buf), "%s in  /  %s out",
		Thousands(fSession.inputTokens).c_str(),
		Thousands(fSession.outputTokens).c_str());
	MovePenTo(r.left + pad, y + fh.ascent);
	DrawString(buf);
	y += _RowHeight();

	// "est" is load-bearing: this is our own arithmetic from published
	// per-token prices, not a figure Anthropic billed us.
	std::snprintf(buf, sizeof(buf), "est $%.4f", fSession.estCost);
	MovePenTo(r.left + pad, y + fh.ascent);
	DrawString(buf);
	y += _RowHeight();

	return y + pad;
}


// ===========================================================================
// UsageWindow
// ===========================================================================

UsageWindow::UsageWindow(BRect frame, const BMessenger& target)
	: BWindow(frame, "Usage", B_TITLED_WINDOW,
		B_ASYNCHRONOUS_CONTROLS | B_AUTO_UPDATE_SIZE_LIMITS),
	  fTarget(target)
{
	fUsage = new UsageView(target);
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fUsage);

	// Zoom shortcuts, because this window has no menu bar to carry them.
	// '=' doubles for '+' so zooming in needs no Shift, as in the chat.
	AddShortcut('+', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('=', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('-', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_OUT));
	AddShortcut('0', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_RESET));
}


void UsageWindow::Refresh()
{
	if (fUsage != nullptr)
		fUsage->Refresh();
}


void UsageWindow::SetSessionSummary(const SessionSummary& summary)
{
	if (fUsage != nullptr)
		fUsage->SetSessionSummary(summary);
}


void UsageWindow::SetProjectName(const std::string& name)
{
	if (fUsage != nullptr) {
		fUsage->SetProjectName(name);
		SetTitle(fUsage->Title().c_str());
	}
}


void UsageWindow::SetZoomFactor(float factor)
{
	if (fUsage != nullptr)
		fUsage->SetZoomFactor(factor);
}


void UsageWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_ZOOM_IN:
			if (fUsage != nullptr) fUsage->Zoom(+1);
			break;
		case gui::MSG_ZOOM_OUT:
			if (fUsage != nullptr) fUsage->Zoom(-1);
			break;
		case gui::MSG_ZOOM_RESET:
			if (fUsage != nullptr) fUsage->Zoom(0);
			break;

		case gui::MSG_SHOW_USAGE:
		case gui::MSG_SHOW_USAGE_WIN:
			// ChatWindow owns the toggle, the same way it does the
			// board's: doing half of it here would leave the two
			// disagreeing about which window is in front.
			fTarget.SendMessage(msg->what);
			break;

		default:
			BWindow::MessageReceived(msg);
			break;
	}
}


bool UsageWindow::QuitRequested()
{
	// Hide rather than quit, so reopening is instant and the frame is
	// remembered. ChatWindow::QuitRequested does the real teardown.
	if (!IsHidden())
		Hide();
	return false;
}

} // namespace usage_ui
