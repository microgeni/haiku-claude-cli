#ifndef HAIKU_CLAUDE_CLI_DOCS_VIEW_H
#define HAIKU_CLAUDE_CLI_DOCS_VIEW_H

#include <string>
#include <vector>

#include <ListView.h>
#include <Messenger.h>
#include <TextView.h>
#include <Window.h>

#include "docs_catalog.h"
#include "gui_widgets.h"   // TextFindBar

// The Docs view: the project's documentation, read in place.
//
// A READER, deliberately: the documents are files in the repository and
// editing them belongs to an editor, not to a BTextView grown write
// support. Double-clicking a row hands the file to the system instead:
// the roster launches the preferred app for its type, exactly as the
// user configured it in FileTypes (or Genio, when the session came from
// Genio). The view never hardcodes an editor. The list on the left is the catalog (docs_catalog.h, ROADMAP
// first); the pane on the right renders the selected document through
// the same markdown renderer the chat uses — which is what makes tables
// and rules in a roadmap worth looking at.
//
// Unlike the board, the feed, the reports and the schedule, this view is
// NOT team-gated: documentation exists whenever the project does, and a
// scratch project's README matters in Simple mode. That is why it is not
// registered among the team view items and why Simple mode leaves it
// alone.
namespace docs_ui {

// One row: the document's title with its filename dimmed underneath.
class DocItem : public BListItem {
public:
	explicit DocItem(const docs::Doc& doc);

	void DrawItem(BView* owner, BRect frame, bool complete) override;
	void Update(BView* owner, const BFont* font) override;

	const docs::Doc& Doc() const { return fDoc; }

private:
	docs::Doc fDoc;
};

class DocsView : public BView {
public:
	explicit DocsView(const BMessenger& target);

	void AttachedToWindow() override;

	// Replace the catalog. Selection survives by path; the first fill
	// selects the first document — the roadmap, by the catalog's order.
	// Bodies are read lazily on selection, never here.
	void SetDocs(const std::vector<docs::Doc>& catalog);

	void SetProjectName(const std::string& name);

	const std::string& Title() const { return fTitle; }
	const std::string& TabLabel() const { return fTabLabel; }

	void MessageReceived(BMessage* msg) override;

	// Cmd +/− while this view is in front, the chat's steps exactly.
	// Scales the rendered document; the catalog list stays at its size.
	void Zoom(int delta);
	// The factor itself, for persisting across launches; SetZoomFactor
	// clamps and re-renders, so a restored value behaves like a zoomed one.
	float ZoomFactor() const { return fZoom; }
	void  SetZoomFactor(float factor);

private:
	void _ShowDoc(DocItem* item);
	DocItem* _Selected() const;
	// Double-click: hand the file to the preferred editor for its type
	// (FileTypes), or to Genio when the session came from it.
	void _OpenInEditor(DocItem* item);
	void _UpdateTitle();

	BMessenger  fTarget;
	BListView*  fList   = nullptr;
	BTextView*  fDetail = nullptr;
	TextFindBar* fFindBar = nullptr;
	std::string fProjectName;
	std::string fSelectedPath;
	float       fZoom = 1.0f;
	std::string fTitle;
	std::string fTabLabel;
};

// A window with nothing in it but a DocsView — the Windows-menu form.
// Hides rather than quits, like the board's; ChatWindow quits it for
// real at teardown.
class DocsWindow : public BWindow {
public:
	DocsWindow(BRect frame, const BMessenger& target);

	void SetDocs(const std::vector<docs::Doc>& catalog);
	void SetProjectName(const std::string& name);
	void SetZoomFactor(float factor);

	void MessageReceived(BMessage* msg) override;
	bool QuitRequested() override;

private:
	BMessenger fTarget;
	DocsView*  fDocs = nullptr;   // owned by the view hierarchy
};

} // namespace docs_ui

#endif // HAIKU_CLAUDE_CLI_DOCS_VIEW_H
