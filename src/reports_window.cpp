// reports_window.cpp — see reports_window.h. Modelled on activity_window
// for the split-and-detail shape; the LIST half is a BColumnListView so
// the directory of reports behaves like data: sortable by any column
// now, filterable later, instead of a hand-drawn row per report.

#include "reports_window.h"

#include <algorithm>
#include <ctime>
#include <sstream>

#include <Button.h>
#include <ColumnTypes.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <ScrollView.h>

#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "md_renderer.h"

namespace reports_ui {

namespace {

// Column indices, shared by the row builder and every reader.
enum { kColUnread = 0, kColTitle, kColAuthor, kColWhen };

std::string NameOr(const std::string& name, const char* fallback)
{
	return name.empty() ? std::string(fallback) : name;
}

// Same clock the feed uses: a time for today, a date for anything older.
// Used by the DETAIL header; the list's date column holds the real
// time_t and renders (and sorts) itself.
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


// ── ReportRow ──────────────────────────────────────────────────────────

ReportRow::ReportRow(const reports::Report& report)
	:
	BRow(),
	fReport(report)
{
	// The dot column carries read state: "●" unread, empty read. A
	// character rather than a custom-drawn field keeps the row sortable
	// (click the column and the unread float to one end) for free.
	SetField(new BStringField(fReport.read ? "" : "\xE2\x97\x8F"),
	         kColUnread);
	SetField(new BStringField(fReport.title.c_str()), kColTitle);
	SetField(new BStringField(NameOr(fReport.author, "you").c_str()),
	         kColAuthor);
	SetField(new BDateField(&fReport.created), kColWhen);
}


void
ReportRow::MarkRead()
{
	fReport.read = true;
	if (BStringField* dot =
			dynamic_cast<BStringField*>(GetField(kColUnread)))
		dot->SetString("");
}


// ── ReportList ─────────────────────────────────────────────────────────
// Exists for one override: SelectionChanged is the column list's OWN
// virtual, which spares the view the messenger-target dance BListView
// needs — and is why selection still works identically in the tab and
// the standalone window.

class ReportList : public BColumnListView {
public:
	explicit ReportList(ReportsView* owner)
		:
		BColumnListView("reportlist", 0, B_FANCY_BORDER),
		fOwner(owner)
	{
	}

	void SelectionChanged() override
	{
		BColumnListView::SelectionChanged();
		if (fOwner != nullptr) fOwner->SelectionChanged();
	}

private:
	ReportsView* fOwner;
};


// ── ReportsView ────────────────────────────────────────────────────────

ReportsView::ReportsView(const BMessenger& target)
	:
	BView("reports", B_WILL_DRAW | B_FRAME_EVENTS),
	fTarget(target)
{
	// Otherwise the view draws whatever was in the card view's buffer
	// when it is hosted in a tab rather than a window.
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	fList = new ReportList(this);
	// The dot column is deliberately narrow and titleless; the title
	// column takes the room. Dates sort by value, which is the whole
	// reason the column holds a BDateField and not a string.
	fList->AddColumn(new BStringColumn("", gui::ScalePx(24),
		gui::ScalePx(20), gui::ScalePx(32), B_TRUNCATE_END,
		B_ALIGN_CENTER), kColUnread);
	fList->AddColumn(new BStringColumn("Title", gui::ScalePx(280),
		gui::ScalePx(90), gui::ScalePx(1000), B_TRUNCATE_END),
		kColTitle);
	fList->AddColumn(new BStringColumn("From", gui::ScalePx(140),
		gui::ScalePx(60), gui::ScalePx(400), B_TRUNCATE_END),
		kColAuthor);
	fList->AddColumn(new BDateColumn("When", gui::ScalePx(170),
		gui::ScalePx(90), gui::ScalePx(300)), kColWhen);
	fList->SetSortingEnabled(true);
	// Newest first, the order a pile of reports is read in.
	fList->SetSortColumn(fList->ColumnAt(kColWhen), false, false);
	fList->SetExplicitMinSize(BSize(gui::ScalePx(220), gui::ScalePx(100)));

	// "Mark all as read", the feed's button and the feed's reason: a
	// busy morning should cost one click, not a click per report.
	fReadAllBtn = new BButton("reportreadall", "Mark all as read",
	                          new BMessage(gui::MSG_REPORTS_READ_ALL));
	fReadAllBtn->SetEnabled(false);
	BGroupView* listPane = new BGroupView(B_VERTICAL, 0.0f);
	BLayoutBuilder::Group<>(listPane)
		.Add(fList, 1.0f)
		.AddGroup(B_HORIZONTAL, 0.0f)
			.Add(fReadAllBtn, 0.0f)
			.AddGlue()
		.End()
	.End();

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

	fFindBar = new TextFindBar(fDetail);
	BGroupView* readPane = new BGroupView(B_VERTICAL, gui::ScalePx(4));
	BLayoutBuilder::Group<>(readPane)
		.Add(detailScroll, 1.0f)
		.Add(fFindBar, 0.0f)
	.End();

	// The document gets the larger share, inverting the feed's split: a
	// report is meant to be read, where a feed is meant to be scanned.
	BLayoutBuilder::Group<>(this, B_VERTICAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(6))
		.AddSplit(B_VERTICAL, gui::ScalePx(3))
			.Add(listPane, 1.0f)
			.Add(readPane, 2.0f)
		.End()
	.End();

	_ShowDetail(nullptr);
	_UpdateTitle();
}


void
ReportsView::AttachedToWindow()
{
	BView::AttachedToWindow();
	if (fReadAllBtn != nullptr) fReadAllBtn->SetTarget(this);
}


void
ReportsView::SetProjectName(const std::string& name)
{
	fProjectName = name;
	_UpdateTitle();
}


ReportRow*
ReportsView::_Selected() const
{
	if (fList == nullptr) return nullptr;
	return dynamic_cast<ReportRow*>(fList->CurrentSelection());
}


void
ReportsView::SetReports(const std::vector<reports::Report>& list)
{
	if (fList == nullptr) return;

	// Remember what was open so a refresh does not close it. The view is
	// rebuilt whenever the directory changes, which includes an unrelated
	// report being filed while one is being read.
	const std::string keep = fSelectedPath;

	fList->Clear();

	fUnread = 0;
	ReportRow* reselect = nullptr;
	ReportRow* newest   = nullptr;
	for (const reports::Report& r : list) {
		if (!r.read) ++fUnread;
		ReportRow* row = new ReportRow(r);
		fList->AddRow(row);
		if (!keep.empty() && r.path == keep) reselect = row;
		if (newest == nullptr
		    || r.created > newest->Report().created)
			newest = row;
	}

	if (reselect != nullptr) {
		fList->AddToSelection(reselect);
		fSelectedPath = reselect->Report().path;
	} else {
		// Nothing was open, or what was open is gone. Show the newest —
		// the one the user came here for — but do not mark it read,
		// because they have not clicked it.
		fSelectedPath.clear();
		_ShowDetail(newest);
	}
	_UpdateTitle();
	if (fReadAllBtn != nullptr) fReadAllBtn->SetEnabled(fUnread > 0);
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
ReportsView::_ShowDetail(ReportRow* row)
{
	if (fDetail == nullptr) return;

	std::string text;
	if (row == nullptr) {
		text = "*No reports yet.*\n\nReports filed by the team appear here, "
		       "newest first.";
	} else {
		const reports::Report& r = row->Report();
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


void
ReportsView::SelectionChanged()
{
	ReportRow* const row = _Selected();
	if (row == nullptr) return;

	// Selecting a report IS reading it: the pane below shows the whole
	// document, so there is nothing further to do to have read it.
	if (!row->Report().read) {
		reports::SetRead(row->Report().path, true);
		row->MarkRead();
		if (fUnread > 0) --fUnread;
		_UpdateTitle();
		if (fReadAllBtn != nullptr) fReadAllBtn->SetEnabled(fUnread > 0);
		fList->InvalidateRow(row);
		fTarget.SendMessage(gui::MSG_UNREAD_CHANGED);
	}
	_ShowDetail(row);
	_UpdateTitle();
}


void
ReportsView::_MarkAllRead()
{
	if (fList == nullptr || fUnread == 0) return;
	for (int32 i = 0; i < fList->CountRows(); ++i) {
		ReportRow* const row = dynamic_cast<ReportRow*>(fList->RowAt(i));
		if (row == nullptr || row->Report().read) continue;
		reports::SetRead(row->Report().path, true);
		row->MarkRead();
	}
	fUnread = 0;
	_UpdateTitle();
	if (fReadAllBtn != nullptr) fReadAllBtn->SetEnabled(false);
	fList->Invalidate();
	fTarget.SendMessage(gui::MSG_UNREAD_CHANGED);
}


void
ReportsView::SetZoomFactor(float factor)
{
	if (factor < 0.6f) factor = 0.6f;
	if (factor > 2.5f) factor = 2.5f;
	if (factor == fZoom) return;
	fZoom = factor;
	_ShowDetail(_Selected());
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
	// Re-render the open report at the new size; marking-read is a no-op
	// here, since a report can only be selected by being read.
	_ShowDetail(_Selected());
}


void
ReportsView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_FIND:
			if (fFindBar != nullptr) fFindBar->Toggle();
			break;

		case gui::MSG_ZOOM_IN:    Zoom(+1); break;
		case gui::MSG_ZOOM_OUT:   Zoom(-1); break;
		case gui::MSG_ZOOM_RESET: Zoom(0);  break;

		case gui::MSG_REPORTS_READ_ALL:
			_MarkAllRead();
			break;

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


// ── ReportsWindow ──────────────────────────────────────────────────────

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
	AddShortcut('F', B_COMMAND_KEY, new BMessage(gui::MSG_FIND));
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
ReportsWindow::SetZoomFactor(float factor)
{
	if (fReports != nullptr) fReports->SetZoomFactor(factor);
}


void
ReportsWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_ZOOM_IN:
		case gui::MSG_ZOOM_OUT:
		case gui::MSG_ZOOM_RESET:
		case gui::MSG_FIND:
		case gui::MSG_REPORTS_READ_ALL:
			if (fReports != nullptr) {
				fReports->MessageReceived(msg);
				SetTitle(fReports->Title().c_str());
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
