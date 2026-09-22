// avatar_picker.cpp — see avatar_picker.h.

#include "avatar_picker.h"

#include <algorithm>
#include <memory>

#include <Bitmap.h>
#include <Button.h>
#include <LayoutBuilder.h>
#include <Message.h>
#include <ScrollBar.h>
#include <ScrollView.h>
#include <TranslationUtils.h>

#include "avatar.h"
#include "gui_messages.h"
#include "gui_scale.h"

using gui::ScalePx;

namespace {

const uint32 kMsgCell   = 'aCEL';   // int32 "index"
const uint32 kMsgFile   = 'aFIL';
const uint32 kMsgClear  = 'aCLR';
const uint32 kMsgCancel = 'aCAN';

const float kCell = 56.0f;   // cell pitch, unscaled
const float kFace = 44.0f;   // face size within the cell, unscaled

} // namespace


// ---------------------------------------------------------------------------
// AvatarGridView
// ---------------------------------------------------------------------------

AvatarGridView::AvatarGridView(const std::vector<std::string>& files)
	:
	// B_FRAME_EVENTS is not optional here: without it the app_server never
	// sends the resize notification, FrameResized() is never called, and
	// _Reflow() runs only once — from AttachedToWindow(), while the view is
	// still the layout's unsized placeholder (width -1). That yields one
	// column for the whole pool and a scroll bar sized against a zero-height
	// viewport, so the picker shows a single narrow strip of faces.
	BView("avatargrid", B_WILL_DRAW | B_FRAME_EVENTS),
	fFiles(files)
{
	const float face = ScalePx(kFace);
	fPoolCount = avatar::PoolSize();
	for (int i = 0; i < fPoolCount; ++i)
		fFaces.push_back(avatar::RenderPoolFace(i, face));
	for (const std::string& path : fFiles) {
		std::unique_ptr<BBitmap> src(BTranslationUtils::GetBitmap(path.c_str()));
		// Keep the slot even if the file is unreadable, so indices line
		// up with fFiles; a null draws as an empty cell.
		fFaces.push_back(src ? avatar::ScaleTo(src.get(), face) : nullptr);
	}
	SetViewColor(ui_color(B_PANEL_BACKGROUND_COLOR));
}

AvatarGridView::~AvatarGridView()
{
	for (BBitmap* b : fFaces) delete b;
}

void
AvatarGridView::AttachedToWindow()
{
	BView::AttachedToWindow();
	SetViewColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	_Reflow();
}


void
AvatarGridView::FrameResized(float width, float height)
{
	BView::FrameResized(width, height);
	_Reflow();
}


// Fit as many columns as the current width allows, then size the scroll bar
// to whatever that makes the grid's height.
//
// The grid used to be a fixed eight columns and report its whole extent as
// its minimum size. That works only while the whole grid happens to fit the
// window: once it does not, the minimum forces the scroll view larger than
// the window, which leaves the scroll bar with a range of zero — so the rows
// that do not fit are clipped with no way to reach them, and the columns past
// the window edge are unreachable too (there is no horizontal bar).
void
AvatarGridView::_Reflow()
{
	const float cell = ScalePx(kCell);
	const float w    = Bounds().Width() + 1.0f;
	// Before the first layout pass the view is still the builder's unsized
	// placeholder (width -1). Keep the default column count rather than
	// collapsing to one, in case a Draw() arrives before the first resize.
	if (w >= cell) {
		const int32 cols = std::max<int32>(1, static_cast<int32>(w / cell));
		if (cols != fColumns) {
			fColumns = cols;
			Invalidate();
		}
	}

	BScrollBar* sb = ScrollBar(B_VERTICAL);
	if (sb == nullptr) return;
	const int32 rows =
		(static_cast<int32>(fFaces.size()) + fColumns - 1) / fColumns;
	const float content = std::max<int32>(1, rows) * cell;
	const float visible = Bounds().Height() + 1.0f;
	sb->SetRange(0.0f, std::max(0.0f, content - visible));
	sb->SetProportion(content > 0.0f
		? std::min(1.0f, visible / content) : 1.0f);
	sb->SetSteps(cell / 2.0f, visible);
}


void
AvatarGridView::GetPreferredSize(float* width, float* height)
{
	const float cell = ScalePx(kCell);
	const int32 rows = (static_cast<int32>(fFaces.size()) + fColumns - 1) / fColumns;
	if (width)  *width  = fColumns * cell;
	if (height) *height = std::max<int32>(1, rows) * cell;
}

BSize
AvatarGridView::MinSize()
{
	// Deliberately small: the grid reflows, so it can live in whatever
	// width and height the window gives it. Reporting the full extent here
	// is what previously forced the window to grow and killed scrolling.
	const float cell = ScalePx(kCell);
	return BSize(cell, cell);
}

BSize
AvatarGridView::PreferredSize()
{
	float w, h;
	GetPreferredSize(&w, &h);
	return BSize(w, h);
}

void
AvatarGridView::Draw(BRect /*updateRect*/)
{
	const float cell = ScalePx(kCell);
	const float face = ScalePx(kFace);
	const float pad  = (cell - face) / 2.0f;
	SetDrawingMode(B_OP_ALPHA);
	for (size_t i = 0; i < fFaces.size(); ++i) {
		if (fFaces[i] == nullptr) continue;
		const int32 col = static_cast<int32>(i) % fColumns;
		const int32 row = static_cast<int32>(i) / fColumns;
		const BRect dst(col * cell + pad, row * cell + pad,
		                col * cell + pad + face - 1, row * cell + pad + face - 1);
		DrawBitmap(fFaces[i], fFaces[i]->Bounds(), dst, B_FILTER_BITMAP_BILINEAR);
	}
	SetDrawingMode(B_OP_COPY);
}

int32
AvatarGridView::_CellAt(BPoint where) const
{
	const float cell = ScalePx(kCell);
	if (where.x < 0 || where.y < 0) return -1;
	const int32 col = static_cast<int32>(where.x / cell);
	const int32 row = static_cast<int32>(where.y / cell);
	if (col >= fColumns) return -1;
	const int32 index = row * fColumns + col;
	return index < static_cast<int32>(fFaces.size()) ? index : -1;
}

void
AvatarGridView::MouseDown(BPoint where)
{
	const int32 index = _CellAt(where);
	if (index < 0 || Window() == nullptr) return;
	BMessage msg(kMsgCell);
	msg.AddInt32("index", index);
	Window()->PostMessage(&msg);
}


// ---------------------------------------------------------------------------
// AvatarPicker
// ---------------------------------------------------------------------------

AvatarPicker::AvatarPicker(BWindow* target, const std::string& sessionPath)
	:
	BWindow(BRect(0, 0, ScalePx(480), ScalePx(420)), "Choose a Face",
	        B_TITLED_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
	        B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fTarget(target),
	fSession(sessionPath)
{
	AvatarGridView* grid = new AvatarGridView(avatar::UserPictures());
	BScrollView* scroll = new BScrollView("gridscroll", grid, 0, false, true,
	                                      B_NO_BORDER);

	BButton* file   = new BButton("file", "Choose file\xE2\x80\xA6",
	                              new BMessage(kMsgFile));
	BButton* clear  = new BButton("clear", "Use initials",
	                              new BMessage(kMsgClear));
	BButton* cancel = new BButton("cancel", "Cancel", new BMessage(kMsgCancel));

	BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_SMALL_SPACING)
		.SetInsets(B_USE_WINDOW_SPACING)
		.Add(scroll, 1.0f)
		.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
			.Add(file)
			.Add(clear)
			.AddGlue()
			.Add(cancel)
		.End()
	.End();

	ResizeTo(ScalePx(480), ScalePx(420));
	CenterOnScreen();
}

void
AvatarPicker::MessageReceived(BMessage* msg)
{
	auto reply = [&](uint32 what) {
		BMessage out(what);
		out.AddString("session", fSession.c_str());
		return out;
	};

	switch (msg->what) {
	case kMsgCell: {
		int32 index = -1;
		if (msg->FindInt32("index", &index) != B_OK || index < 0) break;
		BMessage out = reply(gui::MSG_AVATAR_PICKED);
		const int32 pool = avatar::PoolSize();
		if (index < pool) {
			out.AddInt32("pool", index);
		} else {
			const std::vector<std::string> files = avatar::UserPictures();
			const size_t fi = static_cast<size_t>(index - pool);
			if (fi >= files.size()) break;
			out.AddString("file", files[fi].c_str());
		}
		if (fTarget) fTarget->PostMessage(&out);
		PostMessage(B_QUIT_REQUESTED);
		break;
	}

	case kMsgFile: {
		BMessage out = reply(gui::MSG_PERSON_PICTURE_FILE);
		if (fTarget) fTarget->PostMessage(&out);
		PostMessage(B_QUIT_REQUESTED);
		break;
	}

	case kMsgClear: {
		BMessage out = reply(gui::MSG_AVATAR_PICKED);
		out.AddBool("clear", true);
		if (fTarget) fTarget->PostMessage(&out);
		PostMessage(B_QUIT_REQUESTED);
		break;
	}

	case kMsgCancel:
		PostMessage(B_QUIT_REQUESTED);
		break;

	default:
		BWindow::MessageReceived(msg);
	}
}
