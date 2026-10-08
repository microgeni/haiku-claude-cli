// reports_window.cpp — see reports_window.h. Modelled on activity_window.cpp,
// which is the nearest relative: a list of things on disk, a detail pane
// that renders the selected one as Markdown, and read state written back
// as an attribute.

#include "reports_window.h"

#include <algorithm>
#include <ctime>
#include <sstream>

#include <ControlLook.h>
#include <LayoutBuilder.h>
#include <ScrollView.h>

#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "md_renderer.h"

namespace reports_ui {

namespace {

const float kRowPad = 4.0f;

std::string NameOr(const std::string& name, const char* fallback)
{
	return name.empty() ? std::string(fallback) : name;
}

// Same clock the feed uses: a time for today, a date for anything older.
// Reports are read long after they are written, so the date matters more
// here than it does in a live feed.
std::string WhenText(time_t when)
{
	if (when == 0) return "";
	char buf[64];
	const time_t now = std::time(nullptr);
	struct tm whenTm {};
	struct tm nowTm {};
	localtime_r(&when, &whenTm);
	localtime_r(&now, &nowTm);
	const bool today = whenTm.tm_year == nowTm.tm_year
	                && whenTm.tm_yday == nowTm.tm_yday;
	std::strftime(buf, sizeof(buf), today ? "%H:%M" : "%d %b %H:%M", &whenTm);
	return buf;
}

} // namespace


ReportItem::ReportItem(const reports::Report& report)
	:
	BListItem(0, false),
	fReport(report)
{
}


void
ReportItem::Update(BView* owner, const BFont* font)
{
	BListItem::Update(owner, font);
	font_height fh;
	owner->GetFontHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	// Two lines: the title, then its provenance.
	SetHeight(line * 2.0f + gui::ScalePx(kRowPad) * 2.0f);
}


void
ReportItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
{
	const bool selected = IsSelected();

	// Zebra rows, the classic ledger ribbon: even rows on the base
	// colour, odd rows a shade apart, so the eye can ride one stripe
	// across both text lines without drifting into the neighbour. The
	// tint leans whichever way the theme has room to go — lighter on a
	// dark list, darker on a light one — because tinting toward a wall
	// is invisible. Selection still paints over either stripe.
	rgb_color bg;
	if (selected) {
		bg = ui_color(B_LIST_SELECTED_BACKGROUND_COLOR);
	} else {
		bg = ui_color(B_LIST_BACKGROUND_COLOR);
		BListView* const list = dynamic_cast<BListView*>(owner);
		const int32 index = list != nullptr ? list->IndexOf(this) : 0;
		if ((index & 1) == 1) {
			const bool darkTheme = bg.red + bg.green + bg.blue < 3 * 128;
			bg = tint_color(bg, darkTheme ? 0.82f : B_DARKEN_1_TINT);
		}
	}
	owner->SetHighColor(bg);
	owner->SetLowColor(bg);
	owner->FillRect(frame);

	font_height fh;
	owner->GetFontHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	const float pad  = gui::ScalePx(kRowPad);
	const bool unread = !fReport.read;

	// An unread marker in the left margin, as the feed draws it and for
	// the same reason: weight alone is hard to judge on one row.
	if (unread) {
		const float dot = gui::ScalePx(6.0f);
		BRect mark(frame.left + gui::ScalePx(2.0f),
		           frame.top + (frame.Height() - dot) / 2.0f,
		           frame.left + gui::ScalePx(2.0f) + dot,
		           frame.top + (frame.Height() + dot) / 2.0f);
		owner->SetHighColor(kColorUserLabel);
		owner->FillEllipse(mark);
	}

	const float textLeft = frame.left + gui::ScalePx(13.0f);
	const rgb_color textColor = selected
		? ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR)
		: ui_color(B_LIST_ITEM_TEXT_COLOR);

	BFont titleFont(be_plain_font);
	if (unread) titleFont.SetFace(B_BOLD_FACE);
	owner->SetFont(&titleFont);
	owner->SetHighColor(textColor);
	owner->MovePenTo(textLeft, frame.top + pad + fh.ascent);
	owner->DrawString(fReport.title.c_str());

	// Provenance underneath, dimmed: who wrote it and when.
	BFont subFont(be_plain_font);
	subFont.SetSize(be_plain_font->Size() * 0.9f);
	owner->SetFont(&subFont);
	owner->SetHighColor(selected ? textColor : kColorToolLine);
	std::string sub = NameOr(fReport.author, "you");
	const std::string when = WhenText(fReport.created);
	if (!when.empty()) sub += "  \xC2\xB7  " + when;
	owner->MovePenTo(textLeft, frame.top + pad + line + fh.ascent);
	owner->DrawString(sub.c_str());

	owner->SetFont(be_plain_font);
}


ReportsView::ReportsView(const BMessenger& target)
	:
	BView("reports", B_WILL_DRAW | B_FRAME_EVENTS),
	fTarget(target)
{
	// Otherwise the view draws whatever was in the card view's buffer
	// when it is hosted in a tab rather than a window.
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	fList = new BListView("reportlist", B_SINGLE_SELECTION_LIST);
	fList->SetSelectionMessage(new BMessage(gui::MSG_REPORTS_SELECT));
	// Target deferred to AttachedToWindow(): a BMessenger to a view needs
	// a looper, which this view does not have yet.
	BScrollView* listScroll = new BScrollView("reportscroll", fList,
		0, false, true, B_FANCY_BORDER);
	listScroll->SetExplicitMinSize(BSize(gui::ScalePx(220), gui::ScalePx(100)));

	fDetail = new BTextView("reportdetail");
	fDetail->MakeEditable(false);
	fDetail->SetStylable(true);
	fDetail->SetViewColor(kColorChatBg);
	fDetail->SetLowColor(kColorChatBg);
	fDetail->SetFontAndColor(be_plain_font, B_FONT_ALL, &kColorText);
	fDetail->SetWordWrap(true);
	fDetail->SetInsets(gui::ScalePx(6), gui::ScalePx(6),
	                   gui::ScalePx(6), gui::ScalePx(6));
	BScrollView* detailScroll = new BScrollView("reportdetailscroll", fDetail,
		0, false, true, B_FANCY_BORDER);
	detailScroll->SetExplicitMinSize(BSize(B_SIZE_UNSET, gui::ScalePx(120)));

	// The document gets the larger share, inverting the feed's split: a
	// report is meant to be read, where a feed is meant to be scanned.
	BLayoutBuilder::Group<>(this, B_VERTICAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(6))
		.AddSplit(B_VERTICAL, gui::ScalePx(3))
			.Add(listScroll, 1.0f)
			.Add(detailScroll, 2.0f)
		.End()
	.End();

	_ShowDetail(nullptr);
	_UpdateTitle();
}


void
ReportsView::AttachedToWindow()
{
	BView::AttachedToWindow();
	if (fList != nullptr) fList->SetTarget(this);
}


void
ReportsView::SetProjectName(const std::string& name)
{
	fProjectName = name;
	_UpdateTitle();
}


void
ReportsView::SetReports(const std::vector<reports::Report>& list)
{
	if (fList == nullptr) return;

	// Remember what was open so a refresh does not close it. The view is
	// rebuilt whenever the directory changes, which includes an unrelated
	// report being filed while one is being read.
	std::string keep = fSelectedPath;

	for (int32 i = fList->CountItems() - 1; i >= 0; --i)
		delete fList->RemoveItem(i);

	fUnread = 0;
	int32 selectIndex = -1;
	for (const reports::Report& r : list) {
		if (!r.read) ++fUnread;
		ReportItem* item = new ReportItem(r);
		fList->AddItem(item);
		if (!keep.empty() && r.path == keep)
			selectIndex = fList->CountItems() - 1;
	}

	if (selectIndex >= 0) {
		fList->Select(selectIndex);
	} else {
		// Nothing was open, or what was open is gone. Show the newest,
		// which is the one the user came here for — but do not mark it
		// read, because they have not clicked it.
		fSelectedPath.clear();
		_ShowDetail(fList->CountItems() > 0
			? dynamic_cast<ReportItem*>(fList->ItemAt(0)) : nullptr);
	}
	_UpdateTitle();
}


void
ReportsView::_UpdateTitle()
{
	fTitle = "Reports";
	if (!fProjectName.empty()) fTitle += ": " + fProjectName;
	const std::string count = fUnread > 0
		? "  (" + std::to_string(fUnread) + ")" : std::string();
	fTitle   += count;
	fTabLabel = "Reports" + count;
}


void
ReportsView::_ShowDetail(ReportItem* item)
{
	if (fDetail == nullptr) return;

	std::string text;
	if (item == nullptr) {
		text = "*No reports yet.*\n\nReports filed by the team appear here, "
		       "newest first.";
	} else {
		const reports::Report& r = item->Report();
		fSelectedPath = r.path;
		// A header the body does not carry: who and when. The body is
		// the author's own Markdown and is rendered untouched below.
		text = "*" + NameOr(r.author, "you");
		const std::string when = WhenText(r.created);
		if (!when.empty()) text += "  \xC2\xB7  " + when;
		text += "*\n\n" + r.body;
	}

	fDetail->SetText("");
	md::MdRenderer renderer(fDetail);
	renderer.SetAutoScroll(false);
	renderer.SetZoom(fZoom);

	// Fenced code passes through as monospace runs: MdRenderer never sees
	// fences (ChatWindow strips them in the transcript), so this view has
	// to do that job itself, exactly as the feed does.
	std::istringstream in(text);
	std::string line;
	bool inCode = false;
	while (std::getline(in, line)) {
		if (line.rfind("```", 0) == 0) {
			inCode = !inCode;
			continue;
		}
		if (inCode) {
			md::Run run;
			run.monospace = true;
			run.text      = line + "\n";
			renderer.AppendRun(run);
		} else {
			renderer.Write(line + "\n");
		}
	}
	renderer.Flush();
	fDetail->ScrollToOffset(0);
}


ReportItem*
ReportsView::_Selected() const
{
	if (fList == nullptr) return nullptr;
	return dynamic_cast<ReportItem*>(
		fList->ItemAt(fList->CurrentSelection()));
}


void
ReportsView::Zoom(int delta)
{
	// The chat's stepping exactly, so Cmd-+ means one thing everywhere.
	constexpr float kStep = 0.05f;
	constexpr float kMin  = 0.6f;
	constexpr float kMax  = 2.5f;
	if (delta == 0) {
		fZoom = 1.0f;
	} else {
		fZoom += (delta > 0 ? kStep : -kStep);
		if (fZoom < kMin) fZoom = kMin;
		if (fZoom > kMax) fZoom = kMax;
	}
	// Re-render the open report at the new size. Marking-read is a no-op
	// here: a report can only be selected by being read.
	_ShowDetail(_Selected());
}


void
ReportsView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_REPORTS_SELECT:
		{
			if (fList == nullptr) break;
			ReportItem* item =
				dynamic_cast<ReportItem*>(fList->ItemAt(fList->CurrentSelection()));
			if (item == nullptr) break;

			// Selecting a report IS reading it: the pane below shows the
			// whole document, so there is nothing further to do to have
			// read it.
			if (!item->Report().read) {
				reports::SetRead(item->Report().path, true);
				item->MarkRead();
				if (fUnread > 0) --fUnread;
				// Redraw this row alone. A full SetReports would be
				// correct and wasteful: it re-reads every file to
				// repaint one line.
				fList->InvalidateItem(fList->IndexOf(item));
				fTarget.SendMessage(gui::MSG_UNREAD_CHANGED);
			}
			_ShowDetail(item);
			_UpdateTitle();
			break;
		}

		case gui::MSG_ZOOM_IN:    Zoom(+1); break;
		case gui::MSG_ZOOM_OUT:   Zoom(-1); break;
		case gui::MSG_ZOOM_RESET: Zoom(0);  break;

		case gui::MSG_SHOW_REPORTS:
			// ChatWindow owns the toggle, the same way it does the
			// board's: doing half of it here would leave the two
			// disagreeing about which window is in front.
			fTarget.SendMessage(gui::MSG_SHOW_REPORTS);
			break;

		default:
			BView::MessageReceived(msg);
			break;
	}
}


ReportsWindow::ReportsWindow(BRect frame, const BMessenger& target)
	:
	BWindow(frame, "Reports", B_DOCUMENT_WINDOW,
	        B_ASYNCHRONOUS_CONTROLS | B_AUTO_UPDATE_SIZE_LIMITS),
	fTarget(target)
{
	fReports = new ReportsView(target);
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0.0f)
		.Add(fReports)
	.End();

	// Zoom shortcuts, because this window has no menu bar to carry them.
	// '=' doubles for '+' so zooming in needs no Shift, as in the chat.
	AddShortcut('+', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('=', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('-', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_OUT));
	AddShortcut('0', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_RESET));
}


void
ReportsWindow::SetReports(const std::vector<reports::Report>& list)
{
	if (fReports == nullptr) return;
	fReports->SetReports(list);
	SetTitle(fReports->Title().c_str());
}


void
ReportsWindow::SetProjectName(const std::string& name)
{
	if (fReports == nullptr) return;
	fReports->SetProjectName(name);
	SetTitle(fReports->Title().c_str());
}


void
ReportsWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_ZOOM_IN:
		case gui::MSG_ZOOM_OUT:
		case gui::MSG_ZOOM_RESET:
			if (fReports != nullptr) {
				fReports->MessageReceived(msg);
				return;
			}
			break;
		default:
			break;
	}
	BWindow::MessageReceived(msg);
}


bool
ReportsWindow::QuitRequested()
{
	// Hide rather than quit, so the window toggles back with its scroll
	// position and selection intact. ChatWindow::QuitRequested owns the
	// real teardown.
	Hide();
	return false;
}

} // namespace reports_ui
