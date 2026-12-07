#include "gui_widgets.h"

#include <algorithm>
#include <cstdio>

#include <Button.h>
#include <InterfaceDefs.h>
#include <LayoutBuilder.h>
#include <cctype>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <StringView.h>
#include <TextView.h>
#include <View.h>

#include "gui_messages.h"
#include "gui_scale.h"

// ---------------------------------------------------------------------------
// ChoiceModal
// ---------------------------------------------------------------------------

ChoiceModal::ChoiceModal(const std::string& prompt,
                         const std::vector<std::string>& options)
	: BWindow(BRect(0, 0, 360, 100), "Choose",
	          B_MODAL_WINDOW_LOOK, B_MODAL_APP_WINDOW_FEEL,
	          B_NOT_RESIZABLE | B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS),
	  fDoneSem(create_sem(0, "choice_modal"))
{
	BStringView* label = new BStringView("prompt", prompt.c_str());
	label->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	BLayoutBuilder::Group<> builder(this, B_VERTICAL, B_USE_SMALL_SPACING);
	builder.SetInsets(B_USE_WINDOW_SPACING);
	builder.Add(label);
	BButton* first = nullptr;
	for (size_t i = 0; i < options.size(); ++i) {
		BMessage* m = new BMessage('CHpk');
		m->AddInt32("index", static_cast<int32>(i));
		BButton* b = new BButton("opt", options[i].c_str(), m);
		b->SetTarget(this);
		if (i == 0) first = b;
		builder.Add(b);
	}

	// Keyboard a11y: Enter activates the first option, Esc cancels.
	if (first) {
		first->MakeDefault(true);
		first->MakeFocus(true);
	}
	AddShortcut(B_ESCAPE, 0, new BMessage('CHcl'));
	CenterOnScreen();
}

ChoiceModal::~ChoiceModal() { delete_sem(fDoneSem); }

void ChoiceModal::MessageReceived(BMessage* msg)
{
	if (msg->what == 'CHpk') {
		int32 idx = -1;
		msg->FindInt32("index", &idx);
		fResult = idx;
		_Finish();
		return;
	}
	if (msg->what == 'CHcl') {   // Esc — cancel
		fResult = -1;
		_Finish();
		return;
	}
	BWindow::MessageReceived(msg);
}

bool ChoiceModal::QuitRequested()
{
	// Closing the window without a pick counts as cancel.
	_Finish();
	return true;
}

int ChoiceModal::Go()
{
	Show();
	// Block the caller; the window's looper runs MessageReceived on its
	// own thread and releases the semaphore when a choice is made.
	acquire_sem(fDoneSem);
	const int r = fResult;
	if (Lock()) Quit();   // tears down the window + looper
	return r;
}

void ChoiceModal::_Finish()
{
	if (!fFinished) {
		fFinished = true;
		release_sem(fDoneSem);
	}
}

// ---------------------------------------------------------------------------
// RenameModal
// ---------------------------------------------------------------------------

RenameModal::RenameModal(const std::string& current, const char* title,
                         const char* label, const char* okLabel,
                         float widthPx)
	: BWindow(BRect(0, 0, widthPx, 90), title,
	          B_MODAL_WINDOW_LOOK, B_MODAL_APP_WINDOW_FEEL,
	          B_NOT_RESIZABLE | B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS),
	  fDoneSem(create_sem(0, "rename_modal"))
{
	fField = new BTextControl("name", label, current.c_str(),
	                          new BMessage('RNok'));
	fField->SetTarget(this);
	BButton* ok     = new BButton("ok", okLabel, new BMessage('RNok'));
	BButton* cancel = new BButton("cancel", "Cancel", new BMessage('RNcl'));
	ok->MakeDefault(true);

	BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_SMALL_SPACING)
		.SetInsets(B_USE_WINDOW_SPACING)
		.Add(fField)
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
			.AddGlue()
			.Add(cancel)
			.Add(ok)
		.End()
	.End();

	AddShortcut(B_ESCAPE, 0, new BMessage('RNcl'));
	CenterOnScreen();
}

RenameModal::~RenameModal() { delete_sem(fDoneSem); }

void RenameModal::Show()
{
	BWindow::Show();
	if (Lock()) {
		fField->MakeFocus(true);
		if (BTextView* tv = fField->TextView()) tv->SelectAll();
		Unlock();
	}
}

void RenameModal::MessageReceived(BMessage* msg)
{
	if (msg->what == 'RNok') {
		if (const char* t = fField->Text()) fResult = t;
		fAccepted = true;
		_Finish();
		return;
	}
	if (msg->what == 'RNcl') { fResult.clear(); fAccepted = false; _Finish(); return; }
	BWindow::MessageReceived(msg);
}

// Closing the window (title-bar close) is a cancel, not a confirm — leave
// fAccepted false so callers that accept empty input don't act on it.
bool RenameModal::QuitRequested() { _Finish(); return true; }

std::string RenameModal::Go(bool* accepted)
{
	Show();
	acquire_sem(fDoneSem);
	// Read both results BEFORE Quit() — it deletes this window.
	const std::string r  = fResult;
	const bool        ok = fAccepted;
	if (Lock()) Quit();
	if (accepted) *accepted = ok;
	return r;
}

void RenameModal::_Finish()
{
	if (!fFinished) { fFinished = true; release_sem(fDoneSem); }
}

// ---------------------------------------------------------------------------
// NotifySlider
// ---------------------------------------------------------------------------

NotifySlider::NotifySlider(const char* name, const char* label,
                           BMessage* message, int32 minValue, int32 maxValue)
	: BSlider(name, label, message, minValue, maxValue, B_HORIZONTAL)
{
}

void NotifySlider::SetValueLabel(BStringView* label)
{
	fLabel = label;
	_UpdateLabel();
}

void NotifySlider::SetValue(int32 value)
{
	int32 snapped = ((value + 5) / 10) * 10;
	BSlider::SetValue(snapped);
	_UpdateLabel();
}

const char* NotifySlider::UpdateText() const
{
	return nullptr;
}

void NotifySlider::FormatNotifyDelay(int32 seconds, char* out, size_t outSize)
{
	if (seconds <= 0) {
		std::snprintf(out, outSize, "Notify is disabled");
		return;
	}
	const int mins = static_cast<int>(seconds) / 60;
	const int secs = static_cast<int>(seconds) % 60;
	if (mins == 0)
		std::snprintf(out, outSize, "Notify after %ds", secs);
	else if (secs == 0)
		std::snprintf(out, outSize, "Notify after %d %s",
		              mins, mins == 1 ? "minute" : "minutes");
	else
		std::snprintf(out, outSize, "Notify after %d min %ds", mins, secs);
}

void NotifySlider::_UpdateLabel()
{
	if (!fLabel) return;
	char text[40];
	FormatNotifyDelay(Value(), text, sizeof(text));
	fLabel->SetText(text);
}


// ---------------------------------------------------------------------------
// glyph
// ---------------------------------------------------------------------------

void
glyph::DrawBoard(BView* view, BRect rect)
{
	view->PushState();
	view->SetDrawingMode(B_OP_ALPHA);

	const float radius = rect.Width() * 0.18f;
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	view->FillRoundRect(rect, radius, radius);

	BRect inner = rect;
	inner.InsetBy(rect.Width() * 0.17f, rect.Height() * 0.17f);
	const float gap  = inner.Width() * 0.13f;
	const float colW = (inner.Width() - 2.0f * gap) / 3.0f;
	// Stacks of different depth, filled from the top, so it reads as
	// columns holding different amounts of work rather than a bar chart.
	static const float kDepth[3] = { 1.0f, 0.62f, 0.38f };
	view->SetHighColor(255, 255, 255, 235);
	for (int i = 0; i < 3; ++i) {
		const float left = inner.left + i * (colW + gap);
		const float h    = inner.Height() * kDepth[i];
		if (h <= 0.0f || colW <= 0.0f) continue;
		view->FillRect(BRect(left, inner.top, left + colW, inner.top + h));
	}
	view->PopState();
}


void
glyph::DrawActivity(BView* view, BRect rect)
{
	view->PushState();
	view->SetDrawingMode(B_OP_ALPHA);

	const float radius = rect.Width() * 0.18f;
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	view->FillRoundRect(rect, radius, radius);

	BRect inner = rect;
	inner.InsetBy(rect.Width() * 0.20f, rect.Height() * 0.20f);
	// Three rows and two gaps of the same height, each row a leading dot
	// and a line: events in a feed, rather than the paragraph of text
	// that plain lines of equal length would suggest.
	const float rowH = inner.Height() / 5.0f;
	if (rowH <= 0.0f || inner.Width() <= 0.0f) {
		view->PopState();
		return;
	}
	static const float kRun[3] = { 1.0f, 0.70f, 0.86f };
	view->SetHighColor(255, 255, 255, 235);
	for (int i = 0; i < 3; ++i) {
		const float top  = inner.top + i * 2.0f * rowH;
		const float left = inner.left + rowH * 1.6f;
		view->FillEllipse(BRect(inner.left, top, inner.left + rowH, top + rowH));
		if (left >= inner.right) continue;
		view->FillRect(BRect(left, top,
		                     left + (inner.right - left) * kRun[i], top + rowH));
	}
	view->PopState();
}


void
glyph::DrawReports(BView* view, BRect rect)
{
	view->PushState();
	view->SetDrawingMode(B_OP_ALPHA);

	const float radius = rect.Width() * 0.18f;
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	view->FillRoundRect(rect, radius, radius);

	BRect inner = rect;
	inner.InsetBy(rect.Width() * 0.22f, rect.Height() * 0.18f);
	if (inner.Width() <= 0.0f || inner.Height() <= 0.0f) {
		view->PopState();
		return;
	}

	// The sheet, with its top-right corner folded away. Drawn as a
	// polygon rather than a rect so the fold is part of the outline and
	// survives being scaled down to a tree row.
	const float fold = inner.Width() * 0.32f;
	BPoint sheet[5] = {
		BPoint(inner.left,             inner.top),
		BPoint(inner.right - fold,     inner.top),
		BPoint(inner.right,            inner.top + fold),
		BPoint(inner.right,            inner.bottom),
		BPoint(inner.left,             inner.bottom),
	};
	view->SetHighColor(255, 255, 255, 235);
	view->FillPolygon(sheet, 5);

	// Ruled lines: text on the page. The last is short, the way a final
	// line of a paragraph is, which is what makes it read as writing
	// rather than as a table.
	const float rowH = inner.Height() / 7.0f;
	if (rowH <= 0.0f) {
		view->PopState();
		return;
	}
	static const float kRun[3] = { 0.78f, 0.78f, 0.45f };
	const float left = inner.left + inner.Width() * 0.16f;
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	for (int i = 0; i < 3; ++i) {
		const float top = inner.top + inner.Height() * 0.42f + i * 2.0f * rowH;
		if (top + rowH * 0.6f > inner.bottom) break;
		view->FillRect(BRect(left, top,
		                     left + (inner.right - left) * kRun[i] * 0.92f,
		                     top + rowH * 0.6f));
	}
	view->PopState();
}


void
glyph::DrawSchedule(BView* view, BRect rect)
{
	view->PushState();
	view->SetDrawingMode(B_OP_ALPHA);

	const float radius = rect.Width() * 0.18f;
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	view->FillRoundRect(rect, radius, radius);

	BRect dial = rect;
	dial.InsetBy(rect.Width() * 0.20f, rect.Height() * 0.20f);
	if (dial.Width() <= 0.0f || dial.Height() <= 0.0f) {
		view->PopState();
		return;
	}

	// The face. Filled rather than stroked so it stays solid when scaled
	// down to a tree row, where a one-pixel outline disappears.
	view->SetHighColor(255, 255, 255, 235);
	view->FillEllipse(dial);

	// Two hands, from the centre. Drawn as thin rects rather than lines so
	// they keep their weight at any size; the angles are the conventional
	// "ten past ten" of a clock face, which reads as a clock even when the
	// hands are only a few pixels long.
	const BPoint centre(dial.left + dial.Width() / 2.0f,
	                    dial.top + dial.Height() / 2.0f);
	const float thick = std::max(1.0f, dial.Width() * 0.09f);
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	// Hour hand: up and a little left.
	view->FillRect(BRect(centre.x - thick, centre.y - dial.Height() * 0.28f,
	                     centre.x, centre.y + thick * 0.5f));
	// Minute hand: right, slightly above centre.
	view->FillRect(BRect(centre.x - thick * 0.5f, centre.y - thick,
	                     centre.x + dial.Width() * 0.30f, centre.y));
	view->PopState();
}


void
glyph::DrawDocs(BView* view, BRect rect)
{
	view->PushState();
	view->SetDrawingMode(B_OP_ALPHA);

	const float radius = rect.Width() * 0.18f;
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	view->FillRoundRect(rect, radius, radius);

	BRect inner = rect;
	inner.InsetBy(rect.Width() * 0.18f, rect.Height() * 0.24f);
	if (inner.Width() <= 0.0f || inner.Height() <= 0.0f) {
		view->PopState();
		return;
	}

	// Two facing pages, tilted up toward the centre spine the way an
	// open book lies. Drawn as two quads so the valley at the spine is
	// part of the outline and survives tree-row size.
	const float midX = (inner.left + inner.right) / 2.0f;
	const float sag  = inner.Height() * 0.18f;   // spine sits lower
	view->SetHighColor(255, 255, 255, 235);
	BPoint leftPage[4] = {
		BPoint(inner.left,  inner.top + sag),
		BPoint(midX,        inner.top),
		BPoint(midX,        inner.bottom),
		BPoint(inner.left,  inner.bottom - sag * 0.4f),
	};
	view->FillPolygon(leftPage, 4);
	BPoint rightPage[4] = {
		BPoint(midX,         inner.top),
		BPoint(inner.right,  inner.top + sag),
		BPoint(inner.right,  inner.bottom - sag * 0.4f),
		BPoint(midX,         inner.bottom),
	};
	view->FillPolygon(rightPage, 4);

	// The spine: the one line that makes two quads read as a book.
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	view->SetPenSize(std::max(1.0f, rect.Width() * 0.05f));
	view->StrokeLine(BPoint(midX, inner.top),
	                 BPoint(midX, inner.bottom));
	view->SetPenSize(1.0f);
	view->PopState();
}


void
glyph::DrawUsage(BView* view, BRect rect)
{
	view->PushState();
	view->SetDrawingMode(B_OP_ALPHA);

	const float radius = rect.Width() * 0.18f;
	view->SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
	view->FillRoundRect(rect, radius, radius);

	BRect inner = rect;
	inner.InsetBy(rect.Width() * 0.20f, rect.Height() * 0.26f);
	if (inner.Width() <= 0.0f || inner.Height() <= 0.0f) {
		view->PopState();
		return;
	}

	// Two meters, one fuller than the other. The differing fills are the
	// point: a pair of equal bars would read as a list, not a gauge.
	constexpr float kFills[2] = { 0.72f, 0.38f };
	const float gap   = inner.Height() * 0.28f;
	const float barH  = (inner.Height() - gap) / 2.0f;
	if (barH <= 0.0f) {
		view->PopState();
		return;
	}
	const float barRadius = barH * 0.5f;

	for (int i = 0; i < 2; ++i) {
		BRect track = inner;
		track.top    = inner.top + static_cast<float>(i) * (barH + gap);
		track.bottom = track.top + barH;

		// The empty remainder, faint: it is what tells the eye the bar
		// has an end, and so that the filled part is a proportion.
		view->SetHighColor(255, 255, 255, 90);
		view->FillRoundRect(track, barRadius, barRadius);

		BRect fill = track;
		fill.right = track.left + track.Width() * kFills[i];
		// A rounded rect narrower than its own corner radius degenerates
		// into a blob, so fall back to a plain rect when it is that thin.
		view->SetHighColor(255, 255, 255, 235);
		if (fill.Width() >= barRadius * 2.0f)
			view->FillRoundRect(fill, barRadius, barRadius);
		else
			view->FillRect(fill);
	}

	view->PopState();
}


// ── TextFindBar ────────────────────────────────────────────────────────

namespace {
const uint32 kMsgFindLive = 'tfLV';
const uint32 kMsgFindNext = 'tfNX';
} // namespace

TextFindBar::TextFindBar(BTextView* target)
	:
	BGroupView(B_HORIZONTAL, gui::ScalePx(4)),
	fTarget(target)
{
	fQuery = new BTextControl("findquery", "Find:", "",
	                          new BMessage(kMsgFindNext));
	fQuery->SetModificationMessage(new BMessage(kMsgFindLive));
	BButton* next = new BButton("findnext", "Next",
	                            new BMessage(kMsgFindNext));
	BLayoutBuilder::Group<>(this)
		.Add(fQuery, 1.0f)
		.Add(next, 0.0f)
	.End();
	// Hidden until asked for; the reading pane is the point of the view.
	Hide();
}


void
TextFindBar::AttachedToWindow()
{
	BGroupView::AttachedToWindow();
	fQuery->SetTarget(this);
	if (BButton* next = dynamic_cast<BButton*>(FindView("findnext")))
		next->SetTarget(this);
}


void
TextFindBar::Toggle()
{
	if (IsHidden()) {
		Show();
		fQuery->MakeFocus(true);
		// A re-opened bar keeps its last query, so Cmd-F Enter repeats
		// the previous search — the way every editor's bar behaves.
		fQuery->TextView()->SelectAll();
	} else {
		Hide();
		if (fTarget != nullptr) fTarget->Select(0, 0);
	}
}


void
TextFindBar::_Find(int32 from)
{
	if (fTarget == nullptr || fQuery == nullptr) return;
	std::string needle = fQuery->Text();
	if (needle.empty()) return;
	std::string hay = fTarget->Text();
	auto lower = [](std::string& s) {
		for (char& c : s)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	};
	lower(needle);
	lower(hay);
	if (from < 0 || static_cast<size_t>(from) >= hay.size()) from = 0;
	size_t at = hay.find(needle, static_cast<size_t>(from));
	if (at == std::string::npos && from > 0)
		at = hay.find(needle);                      // wrap around
	if (at == std::string::npos) return;            // no match: stay put
	fTarget->Select(static_cast<int32>(at),
	                static_cast<int32>(at + needle.size()));
	fTarget->ScrollToSelection();
}


void
TextFindBar::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case kMsgFindLive:
			// Live search restarts from the top: the match for a longer
			// query is usually not after the match for its prefix.
			_Find(0);
			break;
		case kMsgFindNext: {
			int32 start = 0, end = 0;
			if (fTarget != nullptr) fTarget->GetSelection(&start, &end);
			_Find(end);
			// Enter moves focus off the control on some paths; keep the
			// user typing-and-stepping without re-clicking.
			fQuery->MakeFocus(true);
			break;
		}
		default:
			BGroupView::MessageReceived(msg);
			break;
	}
}
