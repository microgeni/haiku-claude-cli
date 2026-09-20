#ifndef HAIKU_CLAUDE_CLI_SETTINGS_DIALOG_H
#define HAIKU_CLAUDE_CLI_SETTINGS_DIALOG_H

#include <string>
#include <vector>

#include <MenuField.h>
#include <PopUpMenu.h>
#include <Slider.h>
#include <StringView.h>
#include <TextControl.h>
#include <TextView.h>
#include <Window.h>

// SettingsDialog — a free-floating dialog window for per-session settings
// plus this window's project defaults. Contains the system-prompt editor,
// max-tokens field, a notification-delay slider, the working-directory
// field, the project's root and default model, and a Close button. The
// per-session model picker is NOT here: it lives on the window's menu bar.
// Created once (hidden) and shown/hidden on demand; Browse and Close
// actions are forwarded to the parent window (via gui::MSG_BROWSE_WORKDIR /
// gui::MSG_SETTINGS) so the existing ChatWindow handlers stay shared.
//
// Extracted from chat_window so the dialog is a standalone translation unit.
// It couples to the owner only through a generic BWindow* parent and the
// shared gui::MSG_* codes — never a ChatWindow pointer.
class SettingsDialog : public BWindow {
public:
	SettingsDialog(BWindow* parent, const std::string& systemPrompt,
	               int maxTokens, int notifyMinSec,
	               const std::string& workingDir = {},
	               BMenuField* modelField = nullptr);

	// Populate fields from current config.
	void	SetValues(const std::string& systemPrompt, int maxTokens,
	                  int notifyMinSec, const std::string& workingDir = {});

	// Read back edited values.
	std::string	SystemPrompt() const;
	int         MaxTokens() const;
	bool        NotificationsEnabled() const;
	int         NotifyMinSeconds() const;
	std::string WorkingDir() const;

	// "This project" section. Unlike everything above, these are per-window
	// (a window is one project), so the owner pushes them when the dialog
	// opens rather than on every tab switch. `models` is the id list the
	// owner's Model menu currently holds, so the two never disagree.
	// An empty defaultModel means "none": new sessions fall through to the
	// config / last-used tiers of config::ResolveModel.
	void	SetProject(const std::string& root, const std::string& defaultModel,
	                   const std::vector<std::string>& models);
	std::string ProjectDefaultModel() const;

	// "This session" role. `names` is the team for this window's project
	// (agents::All()), `current` the session's role or empty. Rebuilt on
	// each call because the team can change between opens.
	void	SetRoleChoices(const std::vector<std::string>& names,
	                       const std::string& current);
	std::string Role() const;   // "" = unassigned

	bool	IsOpen() const { return fOpen; }
	void	Toggle();

	// Closing the dialog (X button) defers to the parent's MSG_SETTINGS
	// handler so edited values get read back, then hides instead of quitting.
	bool	QuitRequested() override;

private:
	void	_BuildLayout(const std::string& systemPrompt, int maxTokens,
	                     int notifyMinSec, const std::string& workingDir,
	                     BMenuField* modelField);

	BWindow*      fParent         = nullptr;
	BTextView*    fSysPromptView  = nullptr;
	BTextControl* fMaxTokensCtl   = nullptr;
	BSlider*      fNotifyDelay    = nullptr;
	BTextControl* fWorkingDirCtl  = nullptr;
	BStringView*  fProjectRootView   = nullptr; // This project: root path
	BPopUpMenu*   fProjectModelMenu  = nullptr; // This project: default model
	BMenuField*   fProjectModelField = nullptr;
	BPopUpMenu*   fRoleMenu          = nullptr; // This session: role
	BMenuField*   fRoleField         = nullptr;
	bool          fOpen           = false;
};

#endif // HAIKU_CLAUDE_CLI_SETTINGS_DIALOG_H
