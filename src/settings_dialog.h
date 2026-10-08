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

// SettingsDialog — a free-floating dialog window for the window's mode and
// its per-session and per-project defaults. Contains the mode selector
// (Simple / Team), the max-tokens field, a notification-delay slider, the
// working directory as a read-only label, and the project's root and
// default model. The per-session model picker is NOT here: it lives on the
// window's menu bar. Created once (hidden) and shown/hidden on demand;
// Close is forwarded to the parent window (gui::MSG_SETTINGS) so the
// existing ChatWindow handler stays shared.
//
// Three things were deliberately removed rather than hidden.
//
// The system prompt: a conversation's persona comes from its role, and the
// tech lead is the way in to the team, so a free-text prompt here was a
// second, competing source of truth for the same thing.
//
// The role: it set which role an EXISTING conversation is held in. New
// people are created in a role from the sidebar, and role definitions are
// edited in RoleDialog, so this was the odd one out. Reassigning an
// existing conversation is now a hand-edit of <project>/.claude/team.
//
// The working directory: -w <path> and the project directory are the same
// concept (app_main_gui.cpp ArgvReceived), so an editable per-session
// override here only invited the two to disagree. Shown as a label so the
// path is still answerable.
//
// Extracted from chat_window so the dialog is a standalone translation unit.
// It couples to the owner only through a generic BWindow* parent and the
// shared gui::MSG_* codes — never a ChatWindow pointer.
class SettingsDialog : public BWindow {
public:
	SettingsDialog(BWindow* parent, int maxTokens, int notifyMinSec,
	               const std::string& workingDir = {},
	               BMenuField* modelField = nullptr);

	// Populate fields from current config.
	void	SetValues(int maxTokens, int notifyMinSec,
	                  const std::string& workingDir = {});

	// Read back edited values.
	int         MaxTokens() const;
	bool        NotificationsEnabled() const;
	int         NotifyMinSeconds() const;

	// ── Mode ────────────────────────────────────────────────────────────
	// Simple is one conversation with Claude and nothing else: no team, no
	// sidebar, none of the project views. Team is the full thing. Per
	// WINDOW, because a window is one project and the two should be able to
	// sit side by side.
	void	SetTeamMode(bool team);
	bool	TeamMode() const;

	// "This project" section. Unlike everything above, these are per-window
	// (a window is one project), so the owner pushes them when the dialog
	// opens rather than on every tab switch. `models` is the id list the
	// owner's Model menu currently holds, so the two never disagree.
	// An empty defaultModel means "none": new sessions fall through to the
	// config / last-used tiers of config::ResolveModel.
	void	SetProject(const std::string& root, const std::string& defaultModel,
	                   const std::vector<std::string>& models);
	std::string ProjectDefaultModel() const;

	bool	IsOpen() const { return fOpen; }
	void	Toggle();

	// Closing the dialog (X button) defers to the parent's MSG_SETTINGS
	// handler so edited values get read back, then hides instead of quitting.
	bool	QuitRequested() override;

private:
	void	_BuildLayout(int maxTokens, int notifyMinSec,
	                     const std::string& workingDir,
	                     BMenuField* modelField);

	BWindow*      fParent         = nullptr;
	BTextControl* fMaxTokensCtl   = nullptr;
	BSlider*      fNotifyDelay    = nullptr;
	BStringView*  fWorkingDirView = nullptr;   // read-only; see above
	BPopUpMenu*   fModeMenu       = nullptr;   // Simple / Team
	BMenuField*   fModeField      = nullptr;
	BStringView*  fProjectRootView   = nullptr; // This project: root path
	BPopUpMenu*   fProjectModelMenu  = nullptr; // This project: default model
	BMenuField*   fProjectModelField = nullptr;
	bool          fOpen           = false;
};

#endif // HAIKU_CLAUDE_CLI_SETTINGS_DIALOG_H
