// role_dialog.cpp — see role_dialog.h.

#include "role_dialog.h"

#include <cctype>

#include <Alert.h>
#include <Box.h>
#include <Button.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <MenuItem.h>
#include <ScrollView.h>
#include <StringView.h>

#include "gui_messages.h"
#include "gui_scale.h"
#include "paths.h"

using gui::ScalePx;

namespace {

const uint32 kMsgTitleChanged = 'rTIT';
const uint32 kMsgIdChanged    = 'rIDC';
const uint32 kMsgSave         = 'rSAV';
const uint32 kMsgCancel       = 'rCAN';

const char* const kNoneLabel = "(none)";
const char* const kInheritLabel = "(inherit)";

// The colour names Claude Code accepts in agent frontmatter, which is
// what ProjectTreeView knows how to draw.
const char* const kColors[] = {
	"red", "blue", "green", "yellow", "purple", "orange", "pink", "cyan",
	nullptr
};

// "Backend developer" → "backend-developer": what agents use as the id
// and the filename. Lowercase ASCII letters and digits, runs of anything
// else collapsed to one hyphen, none at the ends.
std::string Slug(const std::string& title)
{
	std::string out;
	bool pendingDash = false;
	for (unsigned char c : title) {
		if (std::isalnum(c)) {
			if (pendingDash && !out.empty()) out += '-';
			pendingDash = false;
			out += static_cast<char>(std::tolower(c));
		} else {
			pendingDash = true;
		}
	}
	return out;
}

std::string Marked(BPopUpMenu* menu, const char* noneLabel)
{
	if (menu == nullptr) return {};
	const BMenuItem* item = menu->FindMarked();
	if (item == nullptr || item->Label() == nullptr) return {};
	const std::string label = item->Label();
	return label == noneLabel ? std::string() : label;
}

} // namespace


RoleDialog::RoleDialog(BWindow* target, const agents::Agent* existing,
                       const std::string& projectDir,
                       const std::string& userDir,
                       const std::vector<std::string>& models)
	:
	BWindow(BRect(0, 0, ScalePx(560), ScalePx(520)),
	        existing ? "Edit Role" : "New Role",
	        B_TITLED_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	        B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fTarget(target),
	fProjectDir(projectDir),
	fUserDir(userDir),
	fOriginalPath(existing ? existing->path : std::string())
{
	_BuildLayout(existing, models);
	ResizeTo(ScalePx(560), ScalePx(520));
	CenterOnScreen();
}

void
RoleDialog::_BuildLayout(const agents::Agent* existing,
                         const std::vector<std::string>& models)
{
	// ── Role ────────────────────────────────────────────────────────────────
	fTitle = new BTextControl("title", "Job title:",
		existing ? (existing->title.empty() ? existing->name.c_str()
		                                    : existing->title.c_str())
		         : "",
		nullptr);
	fTitle->SetModificationMessage(new BMessage(kMsgTitleChanged));

	fId = new BTextControl("id", "Id:",
		existing ? existing->name.c_str() : "", nullptr);
	fId->SetModificationMessage(new BMessage(kMsgIdChanged));
	fId->SetToolTip("Filename and the name subagents are called by. "
	                "Derived from the title until you edit it.");
	// Editing keeps the id: renaming the file would orphan every person
	// filed under the old id.
	if (existing != nullptr) {
		fId->SetEnabled(false);
		fIdEdited = true;
	}

	fDescription = new BTextControl("description", "Description:",
		existing ? existing->description.c_str() : "", nullptr);
	fDescription->SetToolTip("One line: when to hand work to this role.");

	fColorMenu = new BPopUpMenu(kNoneLabel);
	fColorMenu->SetRadioMode(true);
	{
		BMenuItem* none = new BMenuItem(kNoneLabel, nullptr);
		fColorMenu->AddItem(none);
		fColorMenu->AddSeparatorItem();
		bool found = false;
		for (int i = 0; kColors[i] != nullptr; ++i) {
			BMenuItem* item = new BMenuItem(kColors[i], nullptr);
			if (existing && existing->color == kColors[i]) {
				item->SetMarked(true);
				found = true;
			}
			fColorMenu->AddItem(item);
		}
		if (!found) none->SetMarked(true);
	}
	BMenuField* colorField = new BMenuField("color", "Colour:", fColorMenu);

	BBox* roleBox = new BBox("rolebox");
	roleBox->SetLabel("Role");
	BGroupView* roleGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	roleGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(roleGroup)
		.Add(fTitle)
		.Add(fId)
		.Add(fDescription)
		.Add(colorField)
	.End();
	roleBox->AddChild(roleGroup);

	// ── Model ───────────────────────────────────────────────────────────────
	fModelMenu = new BPopUpMenu(kInheritLabel);
	fModelMenu->SetRadioMode(true);
	{
		BMenuItem* inherit = new BMenuItem(kInheritLabel, nullptr);
		fModelMenu->AddItem(inherit);
		fModelMenu->AddSeparatorItem();
		bool found = false;
		for (const std::string& id : models) {
			BMenuItem* item = new BMenuItem(id.c_str(), nullptr);
			if (existing && existing->model == id) {
				item->SetMarked(true);
				found = true;
			}
			fModelMenu->AddItem(item);
		}
		if (!found && existing && !existing->model.empty()) {
			BMenuItem* item = new BMenuItem(existing->model.c_str(), nullptr);
			item->SetMarked(true);
			fModelMenu->AddItem(item, 2);
			found = true;
		}
		if (!found) inherit->SetMarked(true);
	}
	BMenuField* modelField = new BMenuField("model", "Default model:", fModelMenu);
	modelField->SetToolTip("What a new person in this role starts on. "
	                       "(inherit) = the project default or last used.");

	BBox* modelBox = new BBox("modelbox");
	modelBox->SetLabel("Model");
	BGroupView* modelGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	modelGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(modelGroup)
		.Add(modelField)
	.End();
	modelBox->AddChild(modelGroup);

	// ── Persona ─────────────────────────────────────────────────────────────
	BStringView* promptLabel = new BStringView("promptlbl",
		"Persona (system prompt for everyone in this role):");
	fPrompt = new BTextView("prompt", B_WILL_DRAW | B_FRAME_EVENTS);
	fPrompt->SetWordWrap(true);
	fPrompt->SetText(existing ? existing->prompt.c_str() : "");
	fPrompt->SetExplicitMinSize(BSize(ScalePx(80), ScalePx(120)));
	BScrollView* promptScroll = new BScrollView("promptscroll", fPrompt,
		0, false, true, B_FANCY_BORDER);
	promptScroll->SetExplicitMinSize(BSize(ScalePx(100), ScalePx(120)));

	fTools = new BTextControl("tools", "Tools:",
		existing ? existing->tools.c_str() : "", nullptr);
	fTools->SetToolTip("Comma-separated allow-list, e.g. Read, Grep, Bash. "
	                   "Empty = all tools. Stored now; enforced when the "
	                   "allow-list work lands.");

	BBox* personaBox = new BBox("personabox");
	personaBox->SetLabel("Persona");
	BGroupView* personaGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	personaGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(personaGroup)
		.Add(promptLabel)
		.Add(promptScroll, 1.0f)
		.Add(fTools)
	.End();
	personaBox->AddChild(personaGroup);

	// ── Lives in ────────────────────────────────────────────────────────────
	fInProject = new BRadioButton("inproject",
		"This project  (.claude/agents \xE2\x80\x94 travels with the repo)", nullptr);
	fInLibrary = new BRadioButton("inlibrary",
		"My library  (follows me between projects)", nullptr);
	// An existing role stays where it is; a new one defaults to the
	// project when there is one, else the library.
	// Compared against the directory the loader scans, not the raw project
	// root: a root spelled with a trailing slash would otherwise not be a
	// prefix of the role's path, and the role would be saved to the library.
	const std::string projectAgents = paths::ProjectAgentsDir(fProjectDir);
	const bool inProject = existing
		? (!fProjectDir.empty()
		   && existing->path.rfind(projectAgents + "/", 0) == 0)
		: !fProjectDir.empty();
	(inProject ? fInProject : fInLibrary)->SetValue(B_CONTROL_ON);
	if (existing != nullptr) {
		fInProject->SetEnabled(false);
		fInLibrary->SetEnabled(false);
	}
	if (fProjectDir.empty()) fInProject->SetEnabled(false);

	BBox* whereBox = new BBox("wherebox");
	whereBox->SetLabel("Lives in");
	BGroupView* whereGroup = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
	whereGroup->GroupLayout()->SetInsets(B_USE_ITEM_INSETS);
	BLayoutBuilder::Group<>(whereGroup)
		.Add(fInProject)
		.Add(fInLibrary)
	.End();
	whereBox->AddChild(whereGroup);

	// ── Buttons ─────────────────────────────────────────────────────────────
	BButton* cancel = new BButton("cancel", "Cancel", new BMessage(kMsgCancel));
	BButton* save   = new BButton("save", existing ? "Save" : "Create",
	                              new BMessage(kMsgSave));
	save->MakeDefault(true);

	BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_SMALL_SPACING)
		.SetInsets(B_USE_WINDOW_SPACING)
		.Add(roleBox, 0.0f)
		.Add(modelBox, 0.0f)
		.Add(personaBox, 1.0f)
		.Add(whereBox, 0.0f)
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
			.AddGlue()
			.Add(cancel)
			.Add(save)
		.End()
	.End();

	fTitle->MakeFocus(true);
}

void
RoleDialog::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
	case kMsgTitleChanged:
		// Keep the id following the title until the user takes it over.
		if (!fIdEdited && fId != nullptr)
			fId->SetText(Slug(fTitle->Text()).c_str());
		break;

	case kMsgIdChanged:
		// Only a real edit counts, not our own SetText above: BTextControl
		// does not send the modification message for programmatic SetText.
		fIdEdited = true;
		break;

	case kMsgSave:
		_Save();
		break;

	case kMsgCancel:
		PostMessage(B_QUIT_REQUESTED);
		break;

	default:
		BWindow::MessageReceived(msg);
	}
}

void
RoleDialog::_Save()
{
	const std::string title = fTitle->Text();
	const std::string id    = Slug(fId->Text());
	const std::string prompt = fPrompt->Text() ? fPrompt->Text() : "";

	std::string why;
	if (title.find_first_not_of(" \t") == std::string::npos)
		why = "A role needs a job title.";
	else if (id.empty())
		why = "The id must contain at least one letter or digit.";
	else if (prompt.find_first_not_of(" \t\n") == std::string::npos)
		why = "A role needs a persona: without one it is not a role, it is "
		      "a plain conversation.";
	if (!why.empty()) {
		BAlert* alert = new BAlert("Role", why.c_str(), "OK", nullptr,
		                           nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
		return;
	}

	BMessage out(gui::MSG_ROLE_SAVE);
	out.AddString("name",        id.c_str());
	out.AddString("title",       title.c_str());
	out.AddString("description", fDescription->Text());
	out.AddString("color",       Marked(fColorMenu, kNoneLabel).c_str());
	out.AddString("model",       Marked(fModelMenu, kInheritLabel).c_str());
	out.AddString("tools",       fTools->Text());
	out.AddString("prompt",      prompt.c_str());
	// The same spelling the loader scans, so the saved file is recognised
	// as the one that was opened rather than as a second copy of it.
	out.AddString("dir", (fInProject->Value() == B_CONTROL_ON
		? paths::ProjectAgentsDir(fProjectDir) : fUserDir).c_str());
	out.AddString("original_path", fOriginalPath.c_str());
	if (fTarget != nullptr) fTarget->PostMessage(&out);
	PostMessage(B_QUIT_REQUESTED);
}
