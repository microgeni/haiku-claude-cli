#include "settings_dialog.h"

#include <cstdlib>
#include <string>

#include <Box.h>
#include <Button.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <MenuItem.h>
#include <ScrollView.h>
#include <StringView.h>

#include "gui_messages.h"
#include "gui_scale.h"
#include "gui_widgets.h"

using gui::ScalePx;

SettingsDialog::SettingsDialog(BWindow* parent, int maxTokens, int notifyMinSec,
                               const std::string& workingDir,
                               BMenuField* modelField)
	: BWindow(BRect(0, 0, ScalePx(640), ScalePx(480)), "Settings",
	          B_TITLED_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	          B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	  fParent(parent)
{
	_BuildLayout(maxTokens, notifyMinSec, workingDir, modelField);
	// Give the window a sensible default size: wide enough to read a full
	// working-directory path, then center it. AUTO_UPDATE_SIZE_LIMITS only
	// sets the minimum, so resize explicitly to the preferred width.
	// Scaled so the dialog grows with the system font on HiDPI displays.
	ResizeTo(ScalePx(640), ScalePx(480));
	CenterOnScreen();
	// Start the looper running but keep the window off-screen: Hide() before
	// Show() leaves a net-hidden window whose looper is alive, so Toggle()
	// can reveal it instantly and the parent can lock it to read values.
	Hide();
	Show();
}

void SettingsDialog::_BuildLayout(int maxTokens,
                                  int notifyMinSec, const std::string& workingDir,
                                  BMenuField* modelField)
{
	// Max tokens field.
	fMaxTokensCtl = new BTextControl("maxtokens", "Max tokens:",
	                                  std::to_string(maxTokens).c_str(), nullptr);

	// Notification delay slider: how long a turn must run before it
	// fires a desktop notification. 0 = notifications disabled. A
	// left-aligned label mirrors the value in plain English.
	BStringView* notifyLabel = new BStringView("notifylbl", "");
	notifyLabel->SetAlignment(B_ALIGN_LEFT);
	NotifySlider* notifySlider = new NotifySlider("notifydelay", nullptr,
	                                              nullptr, 0, 300);
	fNotifyDelay = notifySlider;
	fNotifyDelay->SetHashMarks(B_HASH_MARKS_BOTTOM);
	fNotifyDelay->SetHashMarkCount(7);
	fNotifyDelay->SetKeyIncrementValue(10);
	if (notifyMinSec < 0)   notifyMinSec = 0;
	if (notifyMinSec > 300) notifyMinSec = 300;
	fNotifyDelay->SetValue(notifyMinSec);
	notifySlider->SetValueLabel(notifyLabel);

	// Working directory, as a label. It is not editable because it is not
	// an independent setting: -w <path> and the project directory are the
	// same concept, so a per-session override here only invited the two to
	// disagree. Shown rather than dropped so "where do relative paths
	// resolve?" still has a visible answer.
	fWorkingDirView = new BStringView("workingdir", "");
	fWorkingDirView->SetAlignment(B_ALIGN_LEFT);
	fWorkingDirView->SetTruncation(B_TRUNCATE_MIDDLE);
	fWorkingDirView->SetToolTip("Where relative file paths and tool calls "
	                            "resolve. It follows the project directory "
	                            "(File \xE2\x96\xB8 Project Directory\xE2\x80\xA6).");
	BButton* closeBtn = new BButton("closesettings", "Close",
	                                 new BMessage(gui::MSG_SETTINGS));
	closeBtn->MakeDefault(true);

	// Close is handled by the parent ChatWindow, where the value read-back
	// lives.
	if (fParent)
		closeBtn->SetTarget(fParent);

	// Group the controls into labelled BBoxes, mirroring Genio's ConfigWindow
	// idiom (MakeViewFor wraps each settings group in a BBox with a label).
	// Sections follow docs/TABS_PLAN.md §6.2: what is per-session versus
	// per-project is the thing the labels have to make unmistakable.
	BBox* modelBox = new BBox("modelbox");
	modelBox->SetLabel("This session");
	BGroupView* modelGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	modelGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(modelGroup)
		.Add(fMaxTokensCtl)
	.End();
	// The model picker now lives on the window's menu bar, so modelField is
	// normally null. Kept as an optional parameter rather than removed so
	// the dialog stays usable standalone; adding a null view would crash the
	// layout builder.
	if (modelField != nullptr)
		modelGroup->GroupLayout()->AddView((int32)0, modelField);
	modelBox->AddChild(modelGroup);

	// This project: the root directory (read-only here — it is changed via
	// File ▸ Project Directory…) and the default model new sessions in
	// this window start on. The popup is filled by SetProject() from the
	// owner's live model list; only the "none" entry is fixed.
	BBox* projectBox = new BBox("projectbox");
	projectBox->SetLabel("This project");
	fProjectRootView = new BStringView("projectroot", "");
	fProjectRootView->SetAlignment(B_ALIGN_LEFT);
	fProjectRootView->SetTruncation(B_TRUNCATE_MIDDLE);
	fProjectModelMenu  = new BPopUpMenu("(none)");
	fProjectModelMenu->SetRadioMode(true);
	fProjectModelField = new BMenuField("projectmodel", "Default model:",
	                                    fProjectModelMenu);
	fProjectModelField->SetToolTip("Model that new sessions in this project "
	                               "start on. Sessions opened afterwards "
	                               "inherit from the tab in front, so this "
	                               "only seeds the first one.\n"
	                               "(none) falls back to config.json or the "
	                               "last-used model.");
	BGroupView* projectGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	projectGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(projectGroup)
		.Add(fProjectRootView)
		.Add(fProjectModelField)
	.End();
	projectBox->AddChild(projectGroup);

	// Mode: what this window IS. First because it decides whether most of
	// the rest of the application is present at all.
	BBox* modeBox = new BBox("modebox");
	modeBox->SetLabel("Mode");
	fModeMenu = new BPopUpMenu("Team");
	fModeMenu->SetRadioMode(true);
	{
		BMessage* simple = new BMessage();
		simple->AddBool("team", false);
		fModeMenu->AddItem(new BMenuItem("Simple", simple));
		BMessage* team = new BMessage();
		team->AddBool("team", true);
		BMenuItem* teamItem = new BMenuItem("Team", team);
		teamItem->SetMarked(true);
		fModeMenu->AddItem(teamItem);
	}
	fModeField = new BMenuField("mode", "Mode:", fModeMenu);
	fModeField->SetToolTip("Simple: one conversation with Claude, and "
	                       "nothing else.\nTeam: the project sidebar, the "
	                       "team, and the Board, Activity, Reports and "
	                       "Scheduled Jobs views.");
	BStringView* modeHint = new BStringView("modehint",
		"Simple hides the sidebar and every project view. Nothing is "
		"deleted \xE2\x80\x94 switching back to Team restores it.");
	modeHint->SetHighUIColor(B_PANEL_TEXT_COLOR, B_DARKEN_2_TINT);
	BGroupView* modeGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	modeGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(modeGroup)
		.Add(fModeField)
		.Add(modeHint)
	.End();
	modeBox->AddChild(modeGroup);

	BBox* behaviorBox = new BBox("behaviorbox");
	behaviorBox->SetLabel("Behavior");
	BGroupView* behaviorGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	behaviorGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(behaviorGroup)
		.Add(notifyLabel)
		.Add(fNotifyDelay)
		.Add(fWorkingDirView)
	.End();
	behaviorBox->AddChild(behaviorGroup);

	BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_SMALL_SPACING)
		.SetInsets(B_USE_WINDOW_SPACING)
		.Add(modeBox, 0.0f)
		.Add(modelBox, 0.0f)
		.Add(projectBox, 0.0f)
		.Add(behaviorBox, 0.0f)
		.AddGlue()
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
			.AddGlue()
			.Add(closeBtn)
		.End()
	.End();
}

void SettingsDialog::SetValues(int maxTokens,
                               int notifyMinSec, const std::string& workingDir)
{
	if (fMaxTokensCtl)
		fMaxTokensCtl->SetText(std::to_string(maxTokens).c_str());
	if (fNotifyDelay) {
		if (notifyMinSec < 0)   notifyMinSec = 0;
		if (notifyMinSec > 300) notifyMinSec = 300;
		fNotifyDelay->SetValue(notifyMinSec);
	}
	if (fWorkingDirView) {
		fWorkingDirView->SetText(("Working directory:  "
			+ (workingDir.empty() ? std::string("(none)") : workingDir)).c_str());
	}
}


void SettingsDialog::SetTeamMode(bool team)
{
	if (fModeMenu == nullptr) return;
	for (int32 i = 0; i < fModeMenu->CountItems(); ++i) {
		BMenuItem* item = fModeMenu->ItemAt(i);
		if (item == nullptr || item->Message() == nullptr) continue;
		item->SetMarked(item->Message()->GetBool("team", false) == team);
	}
}


bool SettingsDialog::TeamMode() const
{
	if (fModeMenu == nullptr) return true;
	if (BMenuItem* marked = fModeMenu->FindMarked())
		if (marked->Message() != nullptr)
			return marked->Message()->GetBool("team", true);
	return true;
}

int SettingsDialog::MaxTokens() const
{
	if (!fMaxTokensCtl) return 8192;
	const char* t = fMaxTokensCtl->Text();
	if (!t || t[0] == '\0') return 8192;
	int v = std::atoi(t);
	return (v > 0) ? v : 8192;
}

bool SettingsDialog::NotificationsEnabled() const
{
	// A delay of 0 means notifications are turned off entirely.
	if (!fNotifyDelay) return true;
	return fNotifyDelay->Value() > 0;
}

int SettingsDialog::NotifyMinSeconds() const
{
	if (!fNotifyDelay) return 5;
	return static_cast<int>(fNotifyDelay->Value());
}

namespace {
// Label of the popup entry that means "no project default". Model ids are
// used verbatim as labels for the rest, so reading back is label == id.
const char* const kNoDefaultLabel = "(none)";
}

void SettingsDialog::SetProject(const std::string& root,
                                const std::string& defaultModel,
                                const std::vector<std::string>& models)
{
	if (fProjectRootView) {
		fProjectRootView->SetText(root.empty()
			? "No project directory set (File \xE2\x96\xB8 Project Directory\xE2\x80\xA6)"
			: root.c_str());
	}
	if (!fProjectModelMenu) return;

	// Rebuild from scratch each time: the owner's list may have been
	// replaced by the live fetch since the dialog was last opened.
	fProjectModelMenu->RemoveItems(0, fProjectModelMenu->CountItems(), true);

	BMenuItem* none = new BMenuItem(kNoDefaultLabel, nullptr);
	fProjectModelMenu->AddItem(none);
	fProjectModelMenu->AddSeparatorItem();

	bool found = false;
	for (const std::string& id : models) {
		BMenuItem* item = new BMenuItem(id.c_str(), nullptr);
		if (id == defaultModel) { item->SetMarked(true); found = true; }
		fProjectModelMenu->AddItem(item);
	}
	// A stored default that the live list no longer offers is still the
	// user's choice: show it rather than silently reporting "(none)".
	if (!found && !defaultModel.empty()) {
		BMenuItem* item = new BMenuItem(defaultModel.c_str(), nullptr);
		item->SetMarked(true);
		fProjectModelMenu->AddItem(item, 2);
		found = true;
	}
	if (!found) none->SetMarked(true);

	// Without a project directory there is nowhere to store the choice.
	if (fProjectModelField) fProjectModelField->SetEnabled(!root.empty());
}

std::string SettingsDialog::ProjectDefaultModel() const
{
	if (!fProjectModelMenu) return {};
	const BMenuItem* marked = fProjectModelMenu->FindMarked();
	if (!marked || !marked->Label()) return {};
	const std::string label = marked->Label();
	return label == kNoDefaultLabel ? std::string() : label;
}

void SettingsDialog::Toggle()
{
	fOpen = !fOpen;
	if (fOpen) {
		if (IsHidden())
			Show();
		Activate(true);
	} else {
		if (!IsHidden())
			Hide();
	}
}

bool SettingsDialog::QuitRequested()
{
	// The window is created once and kept alive (hidden) for the life of
	// the app, so a close request from the title-bar X must not actually
	// quit it. Defer to the parent's MSG_SETTINGS handler (which reads the
	// edited values back, then calls Toggle() to hide us).
	if (fOpen && fParent)
		fParent->PostMessage(gui::MSG_SETTINGS);
	return false;
}
