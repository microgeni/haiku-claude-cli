// schedule_window.cpp — see schedule_window.h. Modelled on
// reports_window.cpp: a list of files on disk, a detail pane for the
// selected one, and edits written straight back to the files.

#include "schedule_window.h"

#include <ctime>
#include <string>

#include <Alert.h>
#include <LayoutBuilder.h>
#include <ScrollView.h>
#include <StringView.h>

#include "agents.h"
#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"

namespace schedule_ui {

namespace {

const float kRowPad = 4.0f;

// The editor's own messages. Local to this file: nothing outside needs to
// know how the dialog talks to the view that opened it.
constexpr uint32_t kMsgApply  = 'sjap';
constexpr uint32_t kMsgCancel = 'sjcn';

// "in 4m" / "in 2h 10m" / "now" — how long until the next run. Relative
// rather than absolute because the question a schedule answers is "how
// soon", not "at what o'clock".
std::string UntilText(time_t when, time_t now)
{
	if (when == 0) return "";
	long mins = static_cast<long>(when - now) / 60;
	if (mins <= 0) return "now";
	if (mins < 60) return "in " + std::to_string(mins) + "m";
	const long hours = mins / 60;
	mins %= 60;
	if (hours < 24) {
		return "in " + std::to_string(hours) + "h"
		     + (mins > 0 ? " " + std::to_string(mins) + "m" : "");
	}
	return "in " + std::to_string(hours / 24) + "d "
	     + std::to_string(hours % 24) + "h";
}

// "4m ago" — how long since the last run.
std::string AgoText(time_t when, time_t now)
{
	if (when == 0) return "never run";
	long mins = static_cast<long>(now - when) / 60;
	if (mins < 1)  return "just now";
	if (mins < 60) return std::to_string(mins) + "m ago";
	const long hours = mins / 60;
	if (hours < 24) return std::to_string(hours) + "h ago";
	return std::to_string(hours / 24) + "d ago";
}

} // namespace


// ── JobItem ─────────────────────────────────────────────────────────────

JobItem::JobItem(const schedule::Job& job)
	:
	BListItem(0, false),
	fJob(job)
{
}


void
JobItem::Update(BView* owner, const BFont* font)
{
	BListItem::Update(owner, font);
	font_height fh;
	owner->GetFontHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	// Two lines: the title, then the clock and the last outcome.
	SetHeight(line * 2.0f + gui::ScalePx(kRowPad) * 2.0f);
}


void
JobItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
{
	const bool selected = IsSelected();
	const rgb_color bg = selected
		? ui_color(B_LIST_SELECTED_BACKGROUND_COLOR)
		: ui_color(B_LIST_BACKGROUND_COLOR);
	owner->SetHighColor(bg);
	owner->SetLowColor(bg);
	owner->FillRect(frame);

	font_height fh;
	owner->GetFontHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	const float pad  = gui::ScalePx(kRowPad);
	const time_t now = std::time(nullptr);

	// A marker in the left margin: filled while the job is live, hollow
	// while it is paused. The same idea as the board's unread dot — a row
	// drawn only in a lighter shade is hard to read as "off".
	const float dot = gui::ScalePx(6.0f);
	BRect mark(frame.left + gui::ScalePx(3.0f),
	           frame.top + (frame.Height() - dot) / 2.0f,
	           frame.left + gui::ScalePx(3.0f) + dot,
	           frame.top + (frame.Height() + dot) / 2.0f);
	owner->SetHighColor(fJob.enabled ? kColorUserLabel : kColorToolLine);
	if (fJob.enabled) owner->FillEllipse(mark);
	else              owner->StrokeEllipse(mark);

	const float textLeft = frame.left + gui::ScalePx(15.0f);
	const rgb_color textColor = selected
		? ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR)
		: ui_color(B_LIST_ITEM_TEXT_COLOR);

	BFont titleFont(be_plain_font);
	if (fJob.enabled) titleFont.SetFace(B_BOLD_FACE);
	owner->SetFont(&titleFont);
	owner->SetHighColor(selected || fJob.enabled ? textColor : kColorToolLine);
	owner->MovePenTo(textLeft, frame.top + pad + fh.ascent);
	owner->DrawString(fJob.title.c_str());

	// Underneath, dimmed: who, how often, when next, how last time went.
	BFont subFont(be_plain_font);
	subFont.SetSize(be_plain_font->Size() * 0.9f);
	owner->SetFont(&subFont);
	owner->SetHighColor(selected ? textColor : kColorToolLine);

	std::string sub = fJob.assignee.empty() ? "anyone" : fJob.assignee;
	sub += "  \xC2\xB7  " + schedule::FormatCadence(fJob);
	if (const std::string q = schedule::FormatQuiet(fJob); !q.empty())
		sub += " (not " + q + ")";
	if (!fJob.enabled) {
		sub += "  \xC2\xB7  paused";
	} else if (schedule::InQuietHours(fJob, now)) {
		// Say so explicitly: a row reading "due now" while the quiet
		// window holds it back looks like the schedule is broken.
		sub += "  \xC2\xB7  quiet until "
		     + schedule::FormatTimeOfDay(fJob.quietTo);
	} else if (const time_t due = schedule::NextDue(fJob); due > 0) {
		sub += "  \xC2\xB7  " + UntilText(due, now);
	}
	sub += "  \xC2\xB7  " + AgoText(fJob.lastRun, now);
	if (fJob.lastRun != 0) {
		// An empty status on a job that has run means the run is still in
		// flight — or was interrupted by a quit. Either way it has not
		// come back, which is what to say.
		if (fJob.lastStatus == "failed")   sub += " (failed)";
		else if (fJob.lastStatus.empty())  sub += " (running)";
	}

	owner->MovePenTo(textLeft, frame.top + pad + line + fh.ascent);
	owner->DrawString(sub.c_str());

	owner->SetFont(be_plain_font);
}


// ── JobDialog ───────────────────────────────────────────────────────────

JobDialog::JobDialog(BRect frame, const BMessenger& target,
                     const schedule::Job& job, bool creating,
                     const std::vector<Assignee>& roster)
	:
	BWindow(frame, creating ? "New Scheduled Job" : "Edit Scheduled Job",
	        B_TITLED_WINDOW,
	        B_ASYNCHRONOUS_CONTROLS | B_AUTO_UPDATE_SIZE_LIMITS
	        | B_NOT_ZOOMABLE),
	fTarget(target),
	fJob(job),
	fCreating(creating)
{
	fTitle  = new BTextControl("title",  "Job:",   job.title.c_str(),   nullptr);
	// "Runs as" is a menu, not a text field: the assignee has to be a
	// string team::Match resolves, and a free-text field invited one it
	// does not. Roles come first — see Assignee in the header for why they
	// are the better default for recurring work.
	BPopUpMenu* people = new BPopUpMenu("runsas", true, true);
	bool matched = false;
	bool anyRole = false;
	for (const Assignee& a : roster) {
		if (!a.isRole) continue;
		anyRole = true;
		BMessage* m = new BMessage();
		m->AddString("value", a.value.c_str());
		BMenuItem* item = new BMenuItem(a.label.c_str(), m);
		if (a.value == job.assignee) { item->SetMarked(true); matched = true; }
		people->AddItem(item);
	}
	bool anyPerson = false;
	for (const Assignee& a : roster) {
		if (a.isRole) continue;
		if (!anyPerson && anyRole) people->AddSeparatorItem();
		anyPerson = true;
		BMessage* m = new BMessage();
		m->AddString("value", a.value.c_str());
		BMenuItem* item = new BMenuItem(a.label.c_str(), m);
		if (a.value == job.assignee) { item->SetMarked(true); matched = true; }
		people->AddItem(item);
	}

	// An existing job whose assignee no longer resolves — the role was
	// renamed, the person left. Keep the value and say so, rather than
	// silently reassigning the job to whoever happens to be first in the
	// list.
	if (!job.assignee.empty() && !matched) {
		BMessage* m = new BMessage();
		m->AddString("value", job.assignee.c_str());
		BMenuItem* item = new BMenuItem(
			(job.assignee + "  (not on the team)").c_str(), m);
		item->SetMarked(true);
		people->AddItem(item, 0);
		matched = true;
	}
	if (people->CountItems() == 0) {
		// No team at all: nothing could run this job. Said here rather
		// than at save time, where it would read as a validation quibble.
		BMenuItem* none = new BMenuItem("(nobody on the team)", nullptr);
		none->SetEnabled(false);
		none->SetMarked(true);
		people->AddItem(none);
	} else if (!matched) {
		people->ItemAt(0)->SetMarked(true);
	}
	fPerson = new BMenuField("person", "Runs as:", people);
	fEvery  = new BTextControl("every",  "Every:",
		creating ? "daily" : schedule::FormatEvery(job.everyMin).c_str(),
		nullptr);
	// The time of day. Blank is the old behaviour — count from the last
	// run — so an existing job is unchanged by this field existing.
	fAt = new BTextControl("at", "At:",
		schedule::FormatTimeOfDay(job.atMin).c_str(), nullptr);

	// A role matches every holder and the runner takes whoever is free, so
	// say so: it is the difference between a job that survives someone
	// being busy and one that quietly skips a cycle.
	BStringView* rosterHint = new BStringView("roster",
		"A role runs as whoever in it is free \xE2\x80\x94 better for "
		"recurring work than naming one person.");
	rosterHint->SetHighUIColor(B_PANEL_TEXT_COLOR, B_DARKEN_2_TINT);

	BStringView* everyHint = new BStringView("everyhint",
		"\"30m\", \"2h\", \"daily\", \"2d\", \"weekly\" \xE2\x80\x94 at "
		"least a minute, at most a week. At: optional \"HH:MM\" to pin the "
		"hour (whole-day intervals only); blank counts from the last run.");
	everyHint->SetHighUIColor(B_PANEL_TEXT_COLOR, B_DARKEN_2_TINT);

	fQuietFrom = new BTextControl("quietfrom", "Not between:",
		schedule::FormatTimeOfDay(job.quietFrom).c_str(), nullptr);
	fQuietTo = new BTextControl("quietto", "and:",
		schedule::FormatTimeOfDay(job.quietTo).c_str(), nullptr);
	BStringView* quietHint = new BStringView("quiethint",
		"Optional quiet hours, \"HH:MM\" \xE2\x80\x94 e.g. 02:00 to 09:00. "
		"May cross midnight. Leave both blank to run around the clock.");
	quietHint->SetHighUIColor(B_PANEL_TEXT_COLOR, B_DARKEN_2_TINT);

	fPrompt = new BTextView("prompt");
	fPrompt->SetWordWrap(true);
	fPrompt->SetInsets(gui::ScalePx(6), gui::ScalePx(6),
	                   gui::ScalePx(6), gui::ScalePx(6));
	fPrompt->SetText(job.prompt.c_str());
	BScrollView* promptScroll = new BScrollView("promptscroll", fPrompt,
		0, false, true, B_FANCY_BORDER);
	promptScroll->SetExplicitMinSize(BSize(gui::ScalePx(320),
	                                       gui::ScalePx(140)));

	BStringView* promptHint = new BStringView("prompthint",
		"What they are asked to do each time. They see no conversation and "
		"remember no previous run.");
	promptHint->SetHighUIColor(B_PANEL_TEXT_COLOR, B_DARKEN_2_TINT);

	BButton* ok = new BButton("ok", creating ? "Create" : "Save",
		new BMessage(kMsgApply));
	ok->MakeDefault(true);

	BLayoutBuilder::Group<>(this, B_VERTICAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(10))
		.Add(fTitle)
		.Add(fPerson)
		.Add(rosterHint)
		.AddGroup(B_HORIZONTAL, gui::ScalePx(6))
			.Add(fEvery)
			.Add(fAt)
		.End()
		.Add(everyHint)
		.AddGroup(B_HORIZONTAL, gui::ScalePx(6))
			.Add(fQuietFrom)
			.Add(fQuietTo)
		.End()
		.Add(quietHint)
		.Add(promptHint)
		.Add(promptScroll)
		.AddGroup(B_HORIZONTAL, gui::ScalePx(6))
			.AddGlue()
			.Add(new BButton("cancel", "Cancel", new BMessage(kMsgCancel)))
			.Add(ok)
		.End()
	.End();
}


void
JobDialog::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case kMsgApply:
			_Apply();
			break;
		case kMsgCancel:
			Quit();
			break;
		default:
			BWindow::MessageReceived(msg);
			break;
	}
}


// Validate here, in the dialog, so a mistake can be corrected without
// losing what was typed. The view that receives the message can then
// trust the interval and the required fields.
void
JobDialog::_Apply()
{
	const std::string title  = fTitle  != nullptr ? fTitle->Text()  : "";
	// The marked item's stored value, never its label.
	std::string person;
	if (fPerson != nullptr && fPerson->Menu() != nullptr) {
		if (BMenuItem* marked = fPerson->Menu()->FindMarked())
			if (marked->Message() != nullptr)
				person = marked->Message()->GetString("value", "");
	}
	const std::string every  = fEvery  != nullptr ? fEvery->Text()  : "";
	const std::string prompt = fPrompt != nullptr ? fPrompt->Text() : "";

	auto complain = [this](const char* text) {
		BAlert* a = new BAlert("Scheduled Jobs", text, "OK", nullptr, nullptr,
			B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		a->Go();
	};

	if (title.empty())  { complain("Give the job a short title."); return; }
	if (prompt.empty()) { complain("Say what the job should do."); return; }
	if (person.empty()) {
		complain("Choose who runs it. If the list is empty this project has "
		         "no team yet, so nothing could pick the job up.");
		return;
	}
	// The same parser the frontmatter and the tool use, so "2h" means the
	// same thing in all three places.
	const int mins = agents::ParseSchedule(every);
	if (mins <= 0) {
		complain("That is not an interval I understand. Use \"30m\", \"2h\", "
		         "\"daily\", \"2d\" or \"weekly\".");
		return;
	}

	// The time of day. Blank means none, which is the interval-only
	// behaviour every job had before this field existed.
	const std::string atText = fAt != nullptr ? fAt->Text() : "";
	int atMin = -1;
	if (!atText.empty()) {
		if (!schedule::ParseTimeOfDay(atText, atMin)) {
			complain("Give the time of day as \"HH:MM\", for example 09:00 "
			         "\xE2\x80\x94 or leave At blank to count from the last "
			         "run.");
			return;
		}
		// Refused rather than quietly dropped: the user typed an hour and
		// expects it to apply, and silently ignoring it would leave a job
		// that looks pinned and is not.
		if (!schedule::AtIsUsableWith(atMin, mins)) {
			complain("A time of day needs an interval of whole days \xE2\x80\x94 "
			         "\"daily\", \"2d\", \"weekly\". An interval shorter than "
			         "a day runs several times a day, so one hour cannot say "
			         "when.");
			return;
		}
	}

	// Quiet hours: both blank means none, both set means a window. One of
	// the two is a half-finished thought and is refused rather than
	// quietly ignored — a user who typed one end expects it to apply.
	const std::string qFrom = fQuietFrom != nullptr ? fQuietFrom->Text() : "";
	const std::string qTo   = fQuietTo   != nullptr ? fQuietTo->Text()   : "";
	int quietFrom = -1, quietTo = -1;
	const bool anyQuiet = !qFrom.empty() || !qTo.empty();
	if (anyQuiet) {
		if (!schedule::ParseTimeOfDay(qFrom, quietFrom)
		    || !schedule::ParseTimeOfDay(qTo, quietTo)) {
			complain("Give both quiet-hour times as \"HH:MM\", for example "
			         "02:00 and 09:00 \xE2\x80\x94 or leave both blank.");
			return;
		}
		if (quietFrom == quietTo) {
			complain("Quiet hours from and to the same time would stop the "
			         "job running at all. Use Pause instead.");
			return;
		}
	}

	BMessage out(fCreating ? gui::MSG_SCHEDULE_NEW : gui::MSG_SCHEDULE_EDIT);
	out.AddString("path",   fJob.path.c_str());
	out.AddString("title",  title.c_str());
	out.AddString("person", person.c_str());
	out.AddString("prompt", prompt.c_str());
	out.AddInt32 ("every",  mins);
	out.AddInt32 ("at",     atMin);
	out.AddInt32 ("quietfrom", quietFrom);
	out.AddInt32 ("quietto",   quietTo);
	fTarget.SendMessage(&out);
	Quit();
}


// ── ScheduleView ────────────────────────────────────────────────────────

ScheduleView::ScheduleView(const BMessenger& target)
	:
	BView("schedule", B_WILL_DRAW | B_FRAME_EVENTS),
	fTarget(target)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	fList = new BListView("joblist", B_SINGLE_SELECTION_LIST);
	fList->SetSelectionMessage(new BMessage(gui::MSG_SCHEDULE_SELECT));
	BScrollView* listScroll = new BScrollView("jobscroll", fList,
		0, false, true, B_FANCY_BORDER);
	listScroll->SetExplicitMinSize(BSize(gui::ScalePx(280), gui::ScalePx(120)));

	fDetail = new BTextView("jobdetail");
	fDetail->MakeEditable(false);
	fDetail->SetStylable(false);
	fDetail->SetViewColor(kColorChatBg);
	fDetail->SetLowColor(kColorChatBg);
	fDetail->SetFontAndColor(be_plain_font, B_FONT_ALL, &kColorText);
	fDetail->SetWordWrap(true);
	fDetail->SetInsets(gui::ScalePx(6), gui::ScalePx(6),
	                   gui::ScalePx(6), gui::ScalePx(6));
	BScrollView* detailScroll = new BScrollView("jobdetailscroll", fDetail,
		0, false, true, B_FANCY_BORDER);
	detailScroll->SetExplicitMinSize(BSize(B_SIZE_UNSET, gui::ScalePx(100)));

	fNew    = new BButton("new",    "New" B_UTF8_ELLIPSIS,
		new BMessage(gui::MSG_SCHEDULE_NEW));
	fEdit   = new BButton("edit",   "Edit" B_UTF8_ELLIPSIS,
		new BMessage(gui::MSG_SCHEDULE_EDIT));
	fToggle = new BButton("toggle", "Pause",
		new BMessage(gui::MSG_SCHEDULE_TOGGLE));
	fRunNow = new BButton("runnow", "Run Now",
		new BMessage(gui::MSG_SCHEDULE_RUN_NOW));
	fDelete = new BButton("delete", "Delete",
		new BMessage(gui::MSG_SCHEDULE_DELETE));

	// The list gets the larger share: the prompt pane is a reminder of
	// what a job does, not a document to read like a report.
	BLayoutBuilder::Group<>(this, B_VERTICAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(6))
		.AddSplit(B_VERTICAL, gui::ScalePx(3))
			.Add(listScroll, 2.0f)
			.Add(detailScroll, 1.0f)
		.End()
		.AddGroup(B_HORIZONTAL, gui::ScalePx(6))
			.Add(fNew)
			.Add(fEdit)
			.Add(fToggle)
			.Add(fRunNow)
			.AddGlue()
			.Add(fDelete)
		.End()
	.End();

	_ShowDetail(nullptr);
	_UpdateTitle();
	_UpdateButtons();
}


void
ScheduleView::AttachedToWindow()
{
	BView::AttachedToWindow();
	if (fList   != nullptr) fList->SetTarget(this);
	if (fNew    != nullptr) fNew->SetTarget(this);
	if (fEdit   != nullptr) fEdit->SetTarget(this);
	if (fToggle != nullptr) fToggle->SetTarget(this);
	if (fRunNow != nullptr) fRunNow->SetTarget(this);
	if (fDelete != nullptr) fDelete->SetTarget(this);
}


void
ScheduleView::SetProjectName(const std::string& name)
{
	fProjectName = name;
	_UpdateTitle();
}


void
ScheduleView::SetRoster(const std::vector<Assignee>& roster)
{
	fRoster = roster;
}


void
ScheduleView::SetJobs(const std::vector<schedule::Job>& list)
{
	if (fList == nullptr) return;

	// Remember the selected row: this view is rebuilt every time any job
	// runs, because a run rewrites last_run.
	const std::string keep = fSelectedPath;

	for (int32 i = fList->CountItems() - 1; i >= 0; --i)
		delete fList->RemoveItem(i);

	int32 selectIndex = -1;
	for (const schedule::Job& j : list) {
		fList->AddItem(new JobItem(j));
		if (!keep.empty() && j.path == keep)
			selectIndex = fList->CountItems() - 1;
	}

	if (selectIndex >= 0) {
		fList->Select(selectIndex);
		_ShowDetail(dynamic_cast<JobItem*>(fList->ItemAt(selectIndex)));
	} else {
		fSelectedPath.clear();
		_ShowDetail(nullptr);
	}
	_UpdateTitle();
	_UpdateButtons();
}


JobItem*
ScheduleView::_Selected() const
{
	if (fList == nullptr) return nullptr;
	return dynamic_cast<JobItem*>(fList->ItemAt(fList->CurrentSelection()));
}


void
ScheduleView::_UpdateTitle()
{
	int live = 0;
	if (fList != nullptr) {
		for (int32 i = 0; i < fList->CountItems(); ++i) {
			JobItem* item = dynamic_cast<JobItem*>(fList->ItemAt(i));
			if (item != nullptr && item->Job().enabled) ++live;
		}
	}
	fTitle = "Scheduled Jobs";
	if (!fProjectName.empty()) fTitle += ": " + fProjectName;
	const std::string count = live > 0
		? "  (" + std::to_string(live) + ")" : std::string();
	fTitle   += count;
	fTabLabel = "Scheduled Jobs" + count;
}


// Every button but New needs a selected job, and Pause/Resume says which
// way it will go.
void
ScheduleView::_UpdateButtons()
{
	const JobItem* item = _Selected();
	const bool has = item != nullptr;
	if (fEdit   != nullptr) fEdit->SetEnabled(has);
	if (fRunNow != nullptr) fRunNow->SetEnabled(has);
	if (fDelete != nullptr) fDelete->SetEnabled(has);
	if (fToggle != nullptr) {
		fToggle->SetEnabled(has);
		fToggle->SetLabel(has && !item->Job().enabled ? "Resume" : "Pause");
	}
}


void
ScheduleView::_ShowDetail(JobItem* item)
{
	if (fDetail == nullptr) return;
	if (item == nullptr) {
		fDetail->SetText(
			"No job selected.\n\n"
			"A scheduled job is work that runs itself on an interval, with "
			"nobody present \xE2\x80\x94 a daily summary, an hourly sweep of "
			"the board. Each run is posted to the board as a task, so its "
			"result is recorded where the rest of the team's work is.");
		fDetail->ScrollToOffset(0);
		return;
	}

	const schedule::Job& j = item->Job();
	fSelectedPath = j.path;
	// Read the body on demand: the list does not carry prompts.
	schedule::Job full;
	const std::string prompt = schedule::Read(j.path, full) ? full.prompt
	                                                        : std::string();
	fDetail->SetText(prompt.empty() ? "(this job has no prompt)"
	                                : prompt.c_str());
	fDetail->ScrollToOffset(0);
}


void
ScheduleView::_OpenEditor(bool creating)
{
	schedule::Job job;
	if (!creating) {
		JobItem* item = _Selected();
		if (item == nullptr) return;
		// The full job, prompt included — the dialog edits the body.
		if (!schedule::Read(item->Job().path, job)) return;
	}
	BRect frame(0, 0, gui::ScalePx(460), gui::ScalePx(420));
	if (Window() != nullptr) {
		// Offset from the view's window so the dialog lands over it
		// rather than at the top-left of the screen.
		frame.OffsetBy(Window()->Frame().LeftTop()
			+ BPoint(gui::ScalePx(40), gui::ScalePx(40)));
	}
	JobDialog* dialog = new JobDialog(frame, BMessenger(this), job, creating,
	                                  fRoster);
	dialog->Show();
}


// Apply an edit from the dialog. The model calls are plain file writes,
// so they are safe on the window thread; ChatWindow is told afterwards so
// every surface re-reads the directory.
void
ScheduleView::_ApplyEdit(const BMessage* msg)
{
	const char* path   = nullptr;
	const char* title  = nullptr;
	const char* person = nullptr;
	const char* prompt = nullptr;
	int32 every = 0;
	int32 atMin = -1;
	int32 quietFrom = -1, quietTo = -1;
	msg->FindString("path",   &path);
	msg->FindString("title",  &title);
	msg->FindString("person", &person);
	msg->FindString("prompt", &prompt);
	msg->FindInt32 ("every",  &every);
	msg->FindInt32 ("at",     &atMin);
	msg->FindInt32 ("quietfrom", &quietFrom);
	msg->FindInt32 ("quietto",   &quietTo);
	if (title == nullptr || prompt == nullptr || person == nullptr
	    || every <= 0)
		return;

	if (msg->what == gui::MSG_SCHEDULE_NEW) {
		// The view does not know the project root; ChatWindow does. Hand
		// the whole creation over rather than keep a second copy of the
		// path here, where it could go stale when the project changes.
		BMessage out(gui::MSG_SCHEDULE_NEW);
		out.AddString("title",  title);
		out.AddString("person", person);
		out.AddString("prompt", prompt);
		out.AddInt32 ("every",  every);
		out.AddInt32 ("at",     atMin);
		out.AddInt32 ("quietfrom", quietFrom);
		out.AddInt32 ("quietto",   quietTo);
		fTarget.SendMessage(&out);
		return;
	}

	if (path == nullptr || path[0] == '\0') return;
	schedule::SetTitle(path, title);
	schedule::SetAssignee(path, person);
	schedule::SetPrompt(path, prompt);
	// Interval before time of day: SetInterval drops an `at` the new
	// interval cannot carry, so setting them the other way round would
	// throw away the hour the user just typed.
	schedule::SetInterval(path, every);
	schedule::SetAt(path, atMin);
	schedule::SetQuietHours(path, quietFrom, quietTo);
	_Changed();
}


void
ScheduleView::_Changed()
{
	fTarget.SendMessage(gui::MSG_SCHEDULE_CHANGED);
}


void
ScheduleView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_SCHEDULE_SELECT:
			_ShowDetail(_Selected());
			_UpdateButtons();
			break;

		case gui::MSG_SCHEDULE_NEW:
			// Two senders, distinguished by whether the dialog filled it
			// in: the button opens the editor, the editor sends back the
			// job to create.
			if (msg->HasString("title")) _ApplyEdit(msg);
			else                         _OpenEditor(/*creating=*/true);
			break;

		case gui::MSG_SCHEDULE_EDIT:
			if (msg->HasString("title")) _ApplyEdit(msg);
			else                         _OpenEditor(/*creating=*/false);
			break;

		case gui::MSG_SCHEDULE_TOGGLE:
		{
			JobItem* item = _Selected();
			if (item == nullptr) break;
			schedule::SetEnabled(item->Job().path, !item->Job().enabled);
			_Changed();
			break;
		}

		case gui::MSG_SCHEDULE_RUN_NOW:
		{
			JobItem* item = _Selected();
			if (item == nullptr) break;
			// Only ChatWindow can claim the assignee's session, so this
			// is forwarded rather than done here.
			BMessage run(gui::MSG_SCHEDULE_RUN_NOW);
			run.AddString("path", item->Job().path.c_str());
			fTarget.SendMessage(&run);
			break;
		}

		case gui::MSG_SCHEDULE_DELETE:
		{
			JobItem* item = _Selected();
			if (item == nullptr) break;
			// Confirm: deleting a job throws away a prompt the user
			// wrote, and there is no undo.
			BAlert* a = new BAlert("Scheduled Jobs",
				("Delete the scheduled job \"" + item->Job().title
				 + "\"? Runs already on the board are kept.").c_str(),
				"Cancel", "Delete", nullptr,
				B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			a->SetShortcut(0, B_ESCAPE);
			if (a->Go() != 1) break;
			schedule::Delete(item->Job().path);
			fSelectedPath.clear();
			_Changed();
			break;
		}

		default:
			BView::MessageReceived(msg);
			break;
	}
}


// ── ScheduleWindow ──────────────────────────────────────────────────────

ScheduleWindow::ScheduleWindow(BRect frame, const BMessenger& target)
	:
	BWindow(frame, "Scheduled Jobs", B_DOCUMENT_WINDOW,
	        B_ASYNCHRONOUS_CONTROLS | B_AUTO_UPDATE_SIZE_LIMITS),
	fTarget(target)
{
	fSchedule = new ScheduleView(target);
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0.0f)
		.Add(fSchedule)
	.End();
}


void
ScheduleWindow::SetJobs(const std::vector<schedule::Job>& list)
{
	if (fSchedule == nullptr) return;
	fSchedule->SetJobs(list);
	SetTitle(fSchedule->Title().c_str());
}


void
ScheduleWindow::SetProjectName(const std::string& name)
{
	if (fSchedule == nullptr) return;
	fSchedule->SetProjectName(name);
	SetTitle(fSchedule->Title().c_str());
}


void
ScheduleWindow::SetRoster(const std::vector<Assignee>& roster)
{
	if (fSchedule == nullptr) return;
	fSchedule->SetRoster(roster);
}


bool
ScheduleWindow::QuitRequested()
{
	Hide();
	return false;
}

} // namespace schedule_ui
