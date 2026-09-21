#ifndef HAIKU_CLAUDE_CLI_ROLE_DIALOG_H
#define HAIKU_CLAUDE_CLI_ROLE_DIALOG_H

#include <string>
#include <vector>

#include <MenuField.h>
#include <PopUpMenu.h>
#include <RadioButton.h>
#include <TextControl.h>
#include <TextView.h>
#include <Window.h>

#include "agents.h"

// RoleDialog — create or edit a role: the job a team member holds, stored
// as an agent definition (agents.h). Genio-style labelled boxes:
//
//   Role     job title (id derived), description, colour
//   Model    default for people in this role (the Model menu's live list)
//   Persona  prompt body, tools allow-list
//   Lives in this project (.claude/agents, travels with the repo) or my
//            library (<ConfigDir>/agents, follows me between projects)
//
// A free-floating window with its own looper. Save posts MSG_ROLE_SAVE to
// `target` with the fields as strings plus "dir" (where to write) and
// "original_path" (the file being edited, "" for new, so the window can
// remove the old file when the id — hence filename — changed), then
// quits. Cancel just quits. The dialog never writes files itself.
class RoleDialog : public BWindow {
public:
	// `existing` null for a new role. `models` are the ids to offer.
	RoleDialog(BWindow* target, const agents::Agent* existing,
	           const std::string& projectDir, const std::string& userDir,
	           const std::vector<std::string>& models);

	void MessageReceived(BMessage* msg) override;

private:
	void _BuildLayout(const agents::Agent* existing,
	                  const std::vector<std::string>& models);
	void _Save();

	BWindow*      fTarget      = nullptr;
	std::string   fProjectDir;
	std::string   fUserDir;
	std::string   fOriginalPath;
	bool          fIdEdited    = false;   // user typed in the id field

	BTextControl* fTitle       = nullptr;
	BTextControl* fId          = nullptr;
	BTextControl* fDescription = nullptr;
	BPopUpMenu*   fColorMenu   = nullptr;
	BPopUpMenu*   fModelMenu   = nullptr;
	BTextView*    fPrompt      = nullptr;
	BTextControl* fTools       = nullptr;
	BRadioButton* fInProject   = nullptr;
	BRadioButton* fInLibrary   = nullptr;
};

#endif // HAIKU_CLAUDE_CLI_ROLE_DIALOG_H
