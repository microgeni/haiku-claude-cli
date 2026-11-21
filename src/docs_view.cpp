// docs_view.cpp — see docs_view.h. Modelled on reports_window.cpp, the
// nearest relative: a list of markdown files and a detail pane that
// renders the selected one. It differs where a document differs from a
// report: the split is HORIZONTAL (list left, document right — a
// roadmap is long-form and the reading pane deserves the width), there
// is no read state (a repo file is not a message), and bodies are read
// lazily because a ROADMAP can be large.

#include "docs_view.h"

#include <fstream>
#include <sstream>

#include <Alert.h>
#include <Entry.h>
#include <LayoutBuilder.h>
#include <Roster.h>
#include <ScrollView.h>

#include <cstring>

#include "editor_integration.h"
#include "gui_colors.h"
#include "gui_messages.h"
#include "gui_scale.h"
#include "md_renderer.h"

namespace docs_ui {

namespace {

const float kRowPad = 4.0f;

std::string Slurp(const std::string& path)
{
	std::ifstream in(path);
	std::ostringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

} // namespace


// ── DocItem ────────────────────────────────────────────────────────────

DocItem::DocItem(const docs::Doc& doc)
	:
	BListItem(0, false),
	fDoc(doc)
{
}


void
DocItem::Update(BView* owner, const BFont* font)
{
	BListItem::Update(owner, font);
	font_height fh;
	owner->GetFontHeight(&fh);
	const float line = fh.ascent + fh.descent + fh.leading;
	// Two lines: the title, then the filename.
	SetHeight(line * 2.0f + gui::ScalePx(kRowPad) * 2.0f);
}


void
DocItem::DrawItem(BView* owner, BRect frame, bool /*complete*/)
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
	const float left = frame.left + gui::ScalePx(6.0f);
	const rgb_color textColor = selected
		? ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR)
		: ui_color(B_LIST_ITEM_TEXT_COLOR);

	owner->SetHighColor(textColor);
	owner->MovePenTo(left, frame.top + pad + fh.ascent);
	BString title(fDoc.title.c_str());
	owner->TruncateString(&title, B_TRUNCATE_END,
	                      frame.Width() - gui::ScalePx(12.0f));
	owner->DrawString(title.String());

	// The filename underneath, dimmed: the title says what it is, the
	// leaf says where it lives — "docs/ROADMAP.md" is how the user would
	// name it to an editor or a colleague.
	owner->SetHighColor(selected ? textColor : kColorToolLine);
	owner->MovePenTo(left, frame.top + pad + line + fh.ascent);
	BString leaf(fDoc.leaf.c_str());
	owner->TruncateString(&leaf, B_TRUNCATE_END,
	                      frame.Width() - gui::ScalePx(12.0f));
	owner->DrawString(leaf.String());
}


// ── DocsView ───────────────────────────────────────────────────────────

DocsView::DocsView(const BMessenger& target)
	:
	BView("docs", B_WILL_DRAW | B_FRAME_EVENTS),
	fTarget(target)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	fList = new BListView("doclist", B_SINGLE_SELECTION_LIST);
	fList->SetSelectionMessage(new BMessage(gui::MSG_DOCS_SELECT));
	// Double-click hands the file to an EDITOR — this view stays a
	// reader. Which editor is the system's call: the preferred app for
	// the file's type, exactly as FileTypes configures it (or Genio,
	// when this GUI was launched from it).
	fList->SetInvocationMessage(new BMessage(gui::MSG_DOCS_OPEN));
	fList->SetToolTip("Double-click to open in your editor");
	BScrollView* listScroll = new BScrollView("docscroll", fList,
		0, false, true, B_FANCY_BORDER);
	listScroll->SetExplicitMinSize(BSize(gui::ScalePx(160), gui::ScalePx(120)));
	listScroll->SetExplicitMaxSize(BSize(gui::ScalePx(340), B_SIZE_UNLIMITED));

	fDetail = new BTextView("docdetail");
	fDetail->MakeEditable(false);
	fDetail->SetStylable(true);
	fDetail->SetViewColor(kColorChatBg);
	fDetail->SetLowColor(kColorChatBg);
	fDetail->SetFontAndColor(be_plain_font, B_FONT_ALL, &kColorText);
	fDetail->SetWordWrap(true);
	fDetail->SetInsets(gui::ScalePx(8), gui::ScalePx(8),
	                   gui::ScalePx(8), gui::ScalePx(8));
	BScrollView* detailScroll = new BScrollView("docdetailscroll", fDetail,
		0, false, true, B_FANCY_BORDER);
	detailScroll->SetExplicitMinSize(BSize(gui::ScalePx(320),
	                                       gui::ScalePx(160)));

	// Cmd-F. A roadmap is the longest document in the app; the reading
	// pane must not be the one surface without search.
	fFindBar = new TextFindBar(fDetail);
	BGroupView* readPane = new BGroupView(B_VERTICAL, gui::ScalePx(4));
	BLayoutBuilder::Group<>(readPane)
		.Add(detailScroll, 1.0f)
		.Add(fFindBar, 0.0f)
	.End();

	// List LEFT, document RIGHT: the inverse emphasis of the reports
	// view, because a document is read at length while the catalog is
	// glanced at once.
	BLayoutBuilder::Group<>(this, B_HORIZONTAL, gui::ScalePx(6))
		.SetInsets(gui::ScalePx(6))
		.AddSplit(B_HORIZONTAL, gui::ScalePx(3))
			.Add(listScroll, 0.28f)
			.Add(readPane, 1.0f)
		.End()
	.End();

	_ShowDoc(nullptr);
	_UpdateTitle();
}


void
DocsView::AttachedToWindow()
{
	BView::AttachedToWindow();
	if (fList != nullptr) fList->SetTarget(this);
}


void
DocsView::SetProjectName(const std::string& name)
{
	fProjectName = name;
	_UpdateTitle();
}


void
DocsView::_UpdateTitle()
{
	fTitle = "Docs";
	if (!fProjectName.empty()) fTitle += ": " + fProjectName;
	fTabLabel = "Docs";
}


void
DocsView::SetDocs(const std::vector<docs::Doc>& catalog)
{
	if (fList == nullptr) return;

	// Keep the open document open across a refresh.
	const std::string keep = fSelectedPath;

	for (int32 i = fList->CountItems() - 1; i >= 0; --i)
		delete fList->RemoveItem(i);

	int32 selectIndex = catalog.empty() ? -1 : 0;
	for (const docs::Doc& doc : catalog) {
		fList->AddItem(new DocItem(doc));
		if (!keep.empty() && doc.path == keep)
			selectIndex = fList->CountItems() - 1;
	}

	if (selectIndex >= 0) {
		// Select() fires MSG_DOCS_SELECT through the selection message,
		// which renders the document — including on the first fill,
		// where the catalog's first entry is the roadmap.
		fList->Select(selectIndex);
	} else {
		fSelectedPath.clear();
		_ShowDoc(nullptr);
	}
	_UpdateTitle();
}


void
DocsView::_ShowDoc(DocItem* item)
{
	if (fDetail == nullptr) return;

	std::string text;
	if (item == nullptr) {
		text = "*No documentation found.*\n\nMarkdown files in the project "
		       "root (README.md, ROADMAP.md, \xE2\x80\xA6) and in docs/ "
		       "appear here.";
	} else {
		fSelectedPath = item->Doc().path;
		// Lazily, on every selection: the file on disk is the document,
		// and re-reading a few hundred kilobytes beats showing a stale
		// roadmap beside the editor that just changed it.
		text = Slurp(item->Doc().path);
		if (text.empty())
			text = "*" + item->Doc().leaf + " is empty or unreadable.*";
	}

	fDetail->SetText("");
	md::MdRenderer renderer(fDetail);
	renderer.SetAutoScroll(false);
	renderer.SetZoom(fZoom);

	// Fenced code becomes monospace runs, exactly as the reports pane
	// does it — MdRenderer itself never sees fences.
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


DocItem*
DocsView::_Selected() const
{
	if (fList == nullptr) return nullptr;
	return dynamic_cast<DocItem*>(
		fList->ItemAt(fList->CurrentSelection()));
}


void
DocsView::SetZoomFactor(float factor)
{
	if (factor < 0.6f) factor = 0.6f;
	if (factor > 2.5f) factor = 2.5f;
	if (factor == fZoom) return;
	fZoom = factor;
	_ShowDoc(_Selected());
}


void
DocsView::Zoom(int delta)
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
	// Re-render the open document at the new size — a re-read from disk,
	// which is this view's normal selection behaviour anyway.
	_ShowDoc(_Selected());
}


// Hand the document to an editor; the view itself never edits.
//
// Launched through the roster by entry_ref, which is Haiku's own
// dispatch: the file opens in the PREFERRED APP for its type, exactly
// as the user configured it in FileTypes — StyledEdit, Koder, Pe,
// whatever they chose. No editor is hardcoded here. The one exception
// is a GUI launched from Genio's Tools menu, where the whole session
// already round-trips through Genio, so the document goes there too.
void
DocsView::_OpenInEditor(DocItem* item)
{
	if (item == nullptr) return;
	const std::string& path = item->Doc().path;

	if (editor::LaunchedFromGenio()) {
		editor::OpenInGenio(path);
		return;
	}

	entry_ref ref;
	status_t err = get_ref_for_path(path.c_str(), &ref);
	if (err == B_OK) err = be_roster->Launch(&ref);
	if (err != B_OK && err != B_ALREADY_RUNNING) {
		BAlert* alert = new BAlert("Docs",
			("Could not open " + item->Doc().leaf + " in an editor: "
			 + strerror(err) + "\n\nSet a preferred application for "
			 "this file type in FileTypes.").c_str(),
			"OK", nullptr, nullptr, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
	}
}


void
DocsView::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_DOCS_SELECT:
			_ShowDoc(dynamic_cast<DocItem*>(
				fList->ItemAt(fList->CurrentSelection())));
			break;

		case gui::MSG_FIND:
			if (fFindBar != nullptr) fFindBar->Toggle();
			break;

		case gui::MSG_ZOOM_IN:    Zoom(+1); break;
		case gui::MSG_ZOOM_OUT:   Zoom(-1); break;
		case gui::MSG_ZOOM_RESET: Zoom(0);  break;

		case gui::MSG_DOCS_OPEN:
			_OpenInEditor(dynamic_cast<DocItem*>(
				fList->ItemAt(fList->CurrentSelection())));
			break;

		case gui::MSG_SHOW_DOCS:
			// ChatWindow owns the toggle, as it does for every view.
			fTarget.SendMessage(gui::MSG_SHOW_DOCS);
			break;

		default:
			BView::MessageReceived(msg);
			break;
	}
}


// ── DocsWindow ─────────────────────────────────────────────────────────

DocsWindow::DocsWindow(BRect frame, const BMessenger& target)
	:
	BWindow(frame, "Docs", B_DOCUMENT_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	        B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fTarget(target)
{
	fDocs = new DocsView(target);
	BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
		.Add(fDocs)
	.End();

	// Zoom shortcuts, because this window has no menu bar to carry them.
	AddShortcut('+', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('=', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_IN));
	AddShortcut('-', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_OUT));
	AddShortcut('0', B_COMMAND_KEY, new BMessage(gui::MSG_ZOOM_RESET));
	AddShortcut('F', B_COMMAND_KEY, new BMessage(gui::MSG_FIND));
}


void
DocsWindow::SetZoomFactor(float factor)
{
	if (fDocs != nullptr) fDocs->SetZoomFactor(factor);
}


void
DocsWindow::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case gui::MSG_ZOOM_IN:
		case gui::MSG_ZOOM_OUT:
		case gui::MSG_ZOOM_RESET:
		case gui::MSG_FIND:
			if (fDocs != nullptr) {
				fDocs->MessageReceived(msg);
				return;
			}
			break;
		default:
			break;
	}
	BWindow::MessageReceived(msg);
}


void
DocsWindow::SetDocs(const std::vector<docs::Doc>& catalog)
{
	if (fDocs == nullptr) return;
	fDocs->SetDocs(catalog);
	SetTitle(fDocs->Title().c_str());
}


void
DocsWindow::SetProjectName(const std::string& name)
{
	if (fDocs == nullptr) return;
	fDocs->SetProjectName(name);
	SetTitle(fDocs->Title().c_str());
}


bool
DocsWindow::QuitRequested()
{
	if (!IsHidden()) Hide();
	fTarget.SendMessage(gui::MSG_RAISE_CHAT);
	return false;
}

} // namespace docs_ui
