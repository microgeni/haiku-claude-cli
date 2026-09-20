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

SettingsDialog::SettingsDialog(BWindow* parent, const std::string& systemPrompt,
                               int maxTokens, int notifyMinSec,
                               const std::string& workingDir,
                               BMenuField* modelField)
	: BWindow(BRect(0, 0, ScalePx(640), ScalePx(480)), "Settings",
	          B_TITLED_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	          B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	  fParent(parent)
{
	_BuildLayout(systemPrompt, maxTokens, notifyMinSec, workingDir, modelField);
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

void SettingsDialog::_BuildLayout(const std::string& systemPrompt, int maxTokens,
                                  int notifyMinSec, const std::string& workingDir,
                                  BMenuField* modelField)
{
	// System-prompt label + editor.
	BStringView* sysLabel = new BStringView("syslbl", "System Prompt:");
	fSysPromptView        = new BTextView("sysprompt", B_WILL_DRAW | B_FRAME_EVENTS);
	fSysPromptView->SetWordWrap(true);
	fSysPromptView->SetText(systemPrompt.c_str());
	fSysPromptView->SetExplicitMinSize(BSize(ScalePx(80), ScalePx(80)));
	BScrollView* sysScroll = new BScrollView("sysscroll", fSysPromptView,
	                                          0, false, true, B_FANCY_BORDER);
	sysScroll->SetExplicitMinSize(BSize(ScalePx(100), ScalePx(80)));
	sysScroll->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNLIMITED));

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

	// Working directory field + Browse button.
	// The text control holds the path; the Browse button opens a
	// BFilePanel so the user can pick a directory without typing.
	fWorkingDirCtl = new BTextControl("workingdir", "Working directory:",
	                                   workingDir.c_str(), nullptr);
	// The empty case is meaningful, so say what it does: this field is the
	// per-session override, and leaving it blank inherits the app-wide
	// File \xE2\x96\xB8 Project Directory.
	fWorkingDirCtl->SetToolTip("Directory this conversation uses as the root "
	                            "for relative file paths and tool calls.\n"
	                            "Leave empty to use the project directory "
	                            "(File \xE2\x96\xB8 Project Directory\xE2\x80\xA6).");
	// Make the path field roomy enough to read a full path without scrolling.
	fWorkingDirCtl->SetExplicitMinSize(BSize(ScalePx(360), B_SIZE_UNSET));
	BButton* browseBtn = new BButton("browseworkdir", "Browse" B_UTF8_ELLIPSIS,
	                                  new BMessage(gui::MSG_BROWSE_WORKDIR));
	BButton* closeBtn = new BButton("closesettings", "Close",
	                                 new BMessage(gui::MSG_SETTINGS));
	closeBtn->MakeDefault(true);

	// Browse and Close are handled by the parent ChatWindow (the working-dir
	// BFilePanel and the value read-back logic both live there).
	if (fParent) {
		browseBtn->SetTarget(fParent);
		closeBtn->SetTarget(fParent);
	}

	// Group the controls into labelled BBoxes, mirroring Genio's ConfigWindow
	// idiom (MakeViewFor wraps each settings group in a BBox with a label).
	// Sections follow docs/TABS_PLAN.md §6.2: what is per-session versus
	// per-project is the thing the labels have to make unmistakable.
	BBox* modelBox = new BBox("modelbox");
	modelBox->SetLabel("This session");
	// Role: which member of the project's team this conversation is held
	// with. The agent's prompt is applied at request time (ChatSession),
	// so the system prompt below stays the user's own additions.
	fRoleMenu  = new BPopUpMenu("(none)");
	fRoleMenu->SetRadioMode(true);
	fRoleField = new BMenuField("role", "Role:", fRoleMenu);
	fRoleField->SetToolTip("The team role this conversation is held in. "
	                       "Its agent definition supplies the persona and, "
	                       "optionally, the model.\n(none) = a plain "
	                       "conversation.");
	BGroupView* modelGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	modelGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(modelGroup)
		.Add(fRoleField)
		.Add(fMaxTokensCtl)
		.Add(sysLabel)
		.Add(sysScroll, 1.0f)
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

	BBox* behaviorBox = new BBox("behaviorbox");
	behaviorBox->SetLabel("Behavior");
	BGroupView* behaviorGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	behaviorGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(behaviorGroup)
		.Add(notifyLabel)
		.Add(fNotifyDelay)
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
			.Add(fWorkingDirCtl, 1.0f)
			.Add(browseBtn, 0.0f)
		.End()
	.End();
	behaviorBox->AddChild(behaviorGroup);

	BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_SMALL_SPACING)
		.SetInsets(B_USE_WINDOW_SPACING)
		.Add(modelBox, 1.0f)
		.Add(projectBox, 0.0f)
		.Add(behaviorBox, 0.0f)
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
			.AddGlue()
			.Add(closeBtn)
		.End()
	.End();
}

void SettingsDialog::SetValues(const std::string& systemPrompt, int maxTokens,
                               int notifyMinSec, const std::string& workingDir)
{
	if (fSysPromptView)
		fSysPromptView->SetText(systemPrompt.c_str());
	if (fMaxTokensCtl)
		fMaxTokensCtl->SetText(std::to_string(maxTokens).c_str());
	if (fNotifyDelay) {
		if (notifyMinSec < 0)   notifyMinSec = 0;
		if (notifyMinSec > 300) notifyMinSec = 300;
		fNotifyDelay->SetValue(notifyMinSec);
	}
	if (fWorkingDirCtl)
		fWorkingDirCtl->SetText(workingDir.c_str());
}

std::string SettingsDialog::SystemPrompt() const
{
	if (!fSysPromptView) return {};
	const char* t = fSysPromptView->Text();
	return t ? std::string(t) : std::string();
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

std::string SettingsDialog::WorkingDir() const
{
	if (!fWorkingDirCtl) return {};
	const char* t = fWorkingDirCtl->Text();
	return t ? std::string(t) : std::string();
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

void SettingsDialog::SetRoleChoices(const std::vector<std::string>& names,
                                    const std::string& current)
{
	if (!fRoleMenu) return;
	fRoleMenu->RemoveItems(0, fRoleMenu->CountItems(), true);

	BMenuItem* none = new BMenuItem(kNoDefaultLabel, nullptr);
	fRoleMenu->AddItem(none);
	if (!names.empty()) fRoleMenu->AddSeparatorItem();

	bool found = false;
	for (const std::string& name : names) {
		BMenuItem* item = new BMenuItem(name.c_str(), nullptr);
		if (name == current) { item->SetMarked(true); found = true; }
		fRoleMenu->AddItem(item);
	}
	// A role whose definition has gone is still this session's role until
	// the user changes it: show it rather than silently reporting none.
	if (!found && !current.empty()) {
		BMenuItem* item = new BMenuItem(current.c_str(), nullptr);
		item->SetMarked(true);
		fRoleMenu->AddItem(item);
		found = true;
	}
	if (!found) none->SetMarked(true);
}

std::string SettingsDialog::Role() const
{
	if (!fRoleMenu) return {};
	const BMenuItem* marked = fRoleMenu->FindMarked();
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
