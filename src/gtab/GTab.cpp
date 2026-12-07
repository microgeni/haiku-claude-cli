/*
 * Copyright 2024, Andrea Anzani
 * All rights reserved. Distributed under the terms of the MIT license.
 */


#include "GTab.h"

#include <math.h>

#include <Bitmap.h>
#include <ControlLook.h>

#include "TabsContainer.h"


#define TAB_DRAG	'DRAG'
#define ALPHA		200


bool
GTabDropZone::_ValidDragAndDrop(const BMessage* message) const
{
	const GTab* fromTab = reinterpret_cast<const GTab*>(message->GetPointer("tab", nullptr));
	if (fromTab == nullptr)
		return false;

	const TabsContainer* fromContainer = fromTab->Container();
	if (fromContainer == nullptr)
		return false;

	if (this == fromTab)
		return false;

	if (Container()->GetAffinity() == 0 || fromContainer->GetAffinity() == 0)
		return false;

	return Container()->GetAffinity() == fromContainer->GetAffinity();
}


bool
GTabDropZone::DropZoneMouseMoved(BView* view,
								 BPoint where,
								 uint32 transit,
								 const BMessage* dragMessage)
{
	if (dragMessage &&
		dragMessage->what == TAB_DRAG &&
		_ValidDragAndDrop(dragMessage)) {
		switch (transit) {
			case B_ENTERED_VIEW:
			case B_INSIDE_VIEW:
			{
				StartDragging(view);
				return true;
			}
			default:
				StopDragging(view);
				break;
		}
	} else {
		OnMouseMoved(where);
		StopDragging(view);
	}
	return false;
}


bool
GTabDropZone::DropZoneMessageReceived(BMessage* message)
{
	if (message->what == TAB_DRAG) {
		if(_ValidDragAndDrop(message))
			OnDropMessage(message);
		return true;
	}
	return false;
}



// GTab
GTab::GTab(const char* label)
	:
	BView("_tabView_", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE),
	fLayoutItem(nullptr),
	fIsFront(false),
	fLabel(label)
{
}


GTab::~GTab()
{
}


BSize
GTab::MinSize()
{
	BSize size(MaxSize());
	button_width width = Container()->GetGTabView()->TabWidth();
	// TODO: Improve
	if (width != B_WIDTH_FROM_LABEL)
		size.width = 100.0f;
	return size;
}


BSize
GTab::MaxSize()
{
	float labelWidth = 150.0f;
	button_width width = Container()->GetGTabView()->TabWidth();
	// TODO: Improve
	if (width == B_WIDTH_FROM_LABEL) {
		labelWidth = StringWidth(Label());
		float spacing = be_control_look->DefaultLabelSpacing();
		labelWidth += spacing * 4;
	}

	return BSize(labelWidth, TabViewTools::DefaultTabHeight());
}


void
GTab::Draw(BRect updateRect)
{
	DrawTab(this, updateRect);
	DropZoneDraw(this, Bounds());
}


void
GTab::DrawTab(BView* owner, BRect updateRect)
{
	BRect frame(owner->Bounds());
	if (fIsFront) {
		frame.left--;
		frame.right++;
	}

	DrawBackground(owner, frame, updateRect, fIsFront);

	if (fIsFront) {
		frame.top += 0.0f;
	} else
		frame.top += 3.0f;

	float spacing = be_control_look->DefaultLabelSpacing();
	frame.InsetBy(spacing, spacing / 2);
	DrawContents(owner, frame, updateRect, fIsFront);
}


void
GTab::DrawBackground(BView* owner, BRect frame, const BRect& updateRect, bool isFront)
{
	rgb_color base = ui_color(B_PANEL_BACKGROUND_COLOR);
	uint32 borders = BControlLook::B_TOP_BORDER | BControlLook::B_BOTTOM_BORDER;

	if (isFront) {
		be_control_look->DrawActiveTab(owner, frame, updateRect, base,
			0, borders);
	} else {
		be_control_look->DrawInactiveTab(owner, frame, updateRect, base,
			0, borders);
	}
}


void
GTab::DrawContents(BView* owner, BRect frame, const BRect& updateRect, bool isFront)
{
	DrawLabel(owner, frame, updateRect, isFront);
}


void
GTab::DrawLabel(BView* owner, BRect frame, const BRect& updateRect, bool isFront)
{
	rgb_color base = ui_color(B_PANEL_BACKGROUND_COLOR);
	be_control_look->DrawLabel(owner, fLabel.String(), frame, updateRect,
		base, 0, BAlignment(B_ALIGN_CENTER, B_ALIGN_MIDDLE));
}


void
GTab::MouseDown(BPoint where)
{
	BMessage* msg = Window()->CurrentMessage();
	if (msg == nullptr)
		return;

	const int32 buttons = msg->GetInt32("buttons", 0);

	if (Container())
		Container()->MouseDownOnTab(this, where, buttons);

	if (buttons & B_PRIMARY_MOUSE_BUTTON) {
		DropZoneMouseDown(where);
	}
}


void
GTab::MouseUp(BPoint where)
{
	DropZoneMouseUp(this, where);
}


void
GTab::MouseMoved(BPoint where, uint32 transit, const BMessage* dragMessage)
{
	DropZoneMouseMoved(this, where, transit, dragMessage);
}


void
GTab::MessageReceived(BMessage* message)
{
	if (DropZoneMessageReceived(message) == false)
		BView::MessageReceived(message);
}


bool
GTab::InitiateDrag(BPoint where)
{
	BMessage message(TAB_DRAG);

	message.AddPointer("tab", this);
	message.AddPointer("tab_container", Container());

	const BRect& updateRect = Bounds();

	BBitmap* dragBitmap = new BBitmap(updateRect, B_RGB32, true);
	if (dragBitmap->IsValid()) {
		BView* view = new BView(dragBitmap->Bounds(), "helper", B_FOLLOW_NONE, B_WILL_DRAW);
		dragBitmap->AddChild(view);
		dragBitmap->Lock();
		DrawTab(view, updateRect);
		view->Sync();
		uint8* bits = reinterpret_cast<uint8*>(dragBitmap->Bits());
		int32 height = dragBitmap->Bounds().IntegerHeight() + 1;
		int32 width = dragBitmap->Bounds().IntegerWidth() + 1;
		int32 bpr = dragBitmap->BytesPerRow();
		for (int32 y = 0; y < height; y++, bits += bpr) {
			uint8* line = bits + 3;
			for (const uint8* end = line + 4 * width; line < end; line += 4)
				*line = ALPHA;
		}
		dragBitmap->Unlock();
	} else {
		delete dragBitmap;
		dragBitmap = nullptr;
	}
	const BRect& frame = updateRect;
	if (dragBitmap != nullptr) {
		DragMessage(&message, dragBitmap, B_OP_ALPHA,
			BPoint(where.x - frame.left, where.y - frame.top));
	} else {
		DragMessage(&message, frame, this);
	}

	return true;
}


void
GTab::SetIsFront(bool isFront)
{
	if (fIsFront == isFront)
		return;

	fIsFront = isFront;
	Invalidate();
}


bool
GTab::IsFront() const
{
	return fIsFront;
}


void
GTab::OnDropMessage(BMessage* message)
{
	Container()->OnDropTab(this, message);
}


///////////////////////////////////////////////////////////////////////////////

//TODO MOve in TabUtils.
// The close button is an icon-like glyph, so size it with be_control_look's
// scale-aware icon sizing rather than a hand-rolled ratio. ComposeIconSize maps
// a base pixel size to the correct size for the current display, so ONE code
// path covers both regular and HiDPI screens.
//
// Verified on two machines:
//   * Starfighter, 3840x2400 @ 2.3x (28pt UI font): base 14 -> 32px  [unchanged]
//   * Taurus,      1x (16pt UI font):                base 14 -> 18px, nudged 19px
// The two look right at those sizes. The <=20px branch tunes ONLY the low-DPI
// case (a small +1 nudge) without touching the HiDPI size, since they scale
// together and can't be dialed in with a single multiplier. These constants
// were tuned by eye on real displays -- change them against real hardware, not
// on paper.
static inline float
CloseButtonWidth()
{
	float w = ceilf(be_control_look->ComposeIconSize(14).Width()) + 1;
	if (w <= 20.0f)                 // ~1x display: nudge slightly
		w = ceilf(w * 0.99f) + 1;
	return w;
}
const int32 kBrightnessBreakValue = 126;

static void inline
IncreaseContrastBy(float& tint, const float& value, const int& brightness)
{
	tint *= 1 + ((brightness >= kBrightnessBreakValue) ? +1 : -1) * value;
}


// GTabCloseButton
GTabCloseButton::GTabCloseButton(const char* label, const BHandler* handler)
	:
	GTab(label),
	fOverCloseRect(false),
	fClicked(false),
	fHandler(handler)
{
}


// TODO: we should better understand how to extend the default sizes.
BSize
GTabCloseButton::MinSize()
{
	return GTab::MinSize();
}


BSize
GTabCloseButton::MaxSize()
{
	BSize s(GTab::MaxSize());
	s.width += CloseButtonWidth();
	return s;
}


void
GTabCloseButton::DrawContents(BView* owner, BRect frame,
										const BRect& updateRect, bool isFront)
{
	BRect labelFrame = frame;
	labelFrame.right -= CloseButtonWidth();
	DrawLabel(owner, labelFrame, updateRect, isFront);
	frame.left = labelFrame.right;
	DrawCloseButton(owner, frame, updateRect, isFront);
}


void
GTabCloseButton::MouseDown(BPoint where)
{
	BMessage* msg = Window()->CurrentMessage();
	if (msg == nullptr)
		return;

	const int32 buttons = msg->GetInt32("buttons", 0);
	if (buttons & B_PRIMARY_MOUSE_BUTTON) {
		BRect closeRect = RectCloseButton();
		bool inside = closeRect.Contains(where);
		if (inside != fClicked) {
			fClicked = inside;
			Invalidate(closeRect);
			return;
		}
	} else if (buttons & B_TERTIARY_MOUSE_BUTTON) {
		CloseButtonClicked();
	}
	GTab::MouseDown(where);
}


void
GTabCloseButton::MouseUp(BPoint where)
{
	if (fClicked) {
		fClicked = false;
		Invalidate();
		BRect closeRect = RectCloseButton();
		bool inside = closeRect.Contains(where);
		if (inside && Container()) {
			CloseButtonClicked();
		}
	}
	GTab::MouseUp(where);
}


void
GTabCloseButton::MouseMoved(BPoint where, uint32 transit,
										const BMessage* dragMessage)
{
	GTab::MouseMoved(where, transit, dragMessage);
	if (dragMessage == nullptr) {
		BRect closeRect = RectCloseButton();
		bool inside = closeRect.Contains(where);
		if (inside != fOverCloseRect) {
			fOverCloseRect = inside;
			if (inside == false)
				fClicked = false;
			Invalidate(closeRect);
		}
	}
}


BRect
GTabCloseButton::RectCloseButton()
{
	BRect frame  = Bounds();
	frame.right -= be_control_look->DefaultLabelSpacing();
	frame.left = frame.right - CloseButtonWidth() + 3;
	frame.bottom -= be_control_look->DefaultLabelSpacing()/2 + TabViewTools::DefaultFontDescent() - 2;
	frame.top = frame.bottom - frame.Width();
	return frame;
}


void
GTabCloseButton::CloseButtonClicked()
{
	// In async messages better to use index or id
	// to avoid concurrency problem
	// (in this case: a process is removing tabs while I'm pressing close)
	BMessage msg(kTVCloseTab);
	msg.AddInt32("index", Container()->IndexOfTab(this));
	BMessenger(fHandler).SendMessage(&msg);
}



void
GTabCloseButton::DrawCloseButton(BView* owner, BRect buttonRect, const BRect& updateRect,
							bool isFront)
{
	BRect closeRect = RectCloseButton();
	rgb_color base = ui_color(B_PANEL_BACKGROUND_COLOR);
	float tint = B_LIGHTEN_1_TINT;
	if (base.Brightness() >= kBrightnessBreakValue) {
		tint = B_DARKEN_1_TINT *1.2f;
	}

	if (fOverCloseRect) {
		// Draw the button frame
		be_control_look->DrawButtonFrame(owner, closeRect, updateRect,
			base, base,
			BControlLook::B_ACTIVATED | BControlLook::B_BLEND_FRAME);

		rgb_color background = ui_color(B_PANEL_BACKGROUND_COLOR);
		be_control_look->DrawButtonBackground(owner, closeRect, updateRect,
			background, BControlLook::B_ACTIVATED);
	} else {
		// Inset the × glyph inside the button rect. Scale the inset with the
		// button size so it stays proportional on HiDPI (was hardcoded 4/4/2/2).
		float inset = ceilf(closeRect.Width() / 5.0f);
		closeRect.top += inset;
		closeRect.left += inset;
		closeRect.right -= inset / 2;
		closeRect.bottom -= inset / 2;
	}

	// Draw the ×
	if (fClicked)
		IncreaseContrastBy(tint, .2f, base.Brightness());

	base = tint_color(base, tint);
	owner->SetHighColor(base);
	// Stroke weight scales with the button so the × isn't hairline on HiDPI.
	float penSize = ceilf(closeRect.Width() / 8.0f);
	if (penSize < 2.0f)
		penSize = 2.0f;
	owner->SetPenSize(penSize);

	owner->StrokeLine(closeRect.LeftTop(), closeRect.RightBottom());
	owner->StrokeLine(closeRect.LeftBottom(), closeRect.RightTop());
	owner->SetPenSize(1);
}


// Filler
Filler::Filler(TabsContainer* tabsContainer)
	: BView("_filler_", B_WILL_DRAW)
{
	SetContainer(tabsContainer);
}


void
Filler::Draw(BRect rect)
{
	BRect bounds(Bounds());
	TabViewTools::DrawTabBackground(this, bounds, rect);
	DropZoneDraw(this, bounds);
}


void
Filler::MouseUp(BPoint where)
{
	DropZoneMouseUp(this, where);
}


void
Filler::MessageReceived(BMessage* message)
{
	if (DropZoneMessageReceived(message) == false)
		BView::MessageReceived(message);
}


void
Filler::MouseMoved(BPoint where, uint32 transit, const BMessage* dragMessage)
{
	DropZoneMouseMoved(this, where, transit, dragMessage);
}


void
Filler::OnDropMessage(BMessage* message)
{
	Container()->OnDropTab(nullptr, message);
}
