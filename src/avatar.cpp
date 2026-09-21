// avatar.cpp — see avatar.h.

#include "avatar.h"

#include <algorithm>
#include <cstdlib>
#include <dirent.h>
#include <map>
#include <memory>

#include <Bitmap.h>
#include <Font.h>
#include <Node.h>
#include <NodeInfo.h>
#include <TranslationUtils.h>
#include <View.h>

#include "name_gen.h"
#include "paths.h"

namespace avatar {

namespace {

const char* const kAvatarAttr = "claude:avatar";
const int         kPoolSize   = 48;

// Scale `src` to a `size`×`size` bitmap in `space`, by drawing it through
// an offscreen view — the standard way to resample on Haiku, and it
// converts colour space as a side effect. Caller owns the result.
BBitmap* Scaled(const BBitmap* src, float size, color_space space)
{
	if (src == nullptr || !src->IsValid()) return nullptr;
	const BRect dst(0, 0, size - 1, size - 1);
	// Draw in RGBA first (views cannot render into CMAP8), then import.
	std::unique_ptr<BBitmap> rgba(new BBitmap(dst, B_RGBA32, true));
	if (!rgba->IsValid()) return nullptr;
	BView* view = new BView(dst, "scale", B_FOLLOW_NONE, B_WILL_DRAW);
	rgba->AddChild(view);
	rgba->Lock();
	view->SetDrawingMode(B_OP_COPY);
	view->DrawBitmap(src, src->Bounds(), dst, B_FILTER_BITMAP_BILINEAR);
	view->Sync();
	rgba->Unlock();
	rgba->RemoveChild(view);
	delete view;
	if (space == B_RGBA32) return rgba.release();

	std::unique_ptr<BBitmap> out(new BBitmap(dst, space));
	if (!out->IsValid()) return nullptr;
	if (out->ImportBits(rgba.get()) != B_OK) return nullptr;
	return out.release();
}

// Write a bitmap as the file's icon at both standard sizes, so Tracker
// shows the face. Best-effort: the claude:avatar attribute is what the
// tree actually renders from.
void StampIcons(BNodeInfo& info, const BBitmap* src)
{
	std::unique_ptr<BBitmap> large(Scaled(src, 32, B_CMAP8));
	std::unique_ptr<BBitmap> mini (Scaled(src, 16, B_CMAP8));
	if (large) info.SetIcon(large.get(), B_LARGE_ICON);
	if (mini)  info.SetIcon(mini.get(),  B_MINI_ICON);
}

std::string ReadAvatarAttr(BNode& node)
{
	char buf[1024];
	const ssize_t n = node.ReadAttr(kAvatarAttr, B_STRING_TYPE, 0,
	                                buf, sizeof(buf) - 1);
	if (n <= 0) return {};
	buf[n] = '\0';
	return buf;
}

// ── The face generator ──────────────────────────────────────────────────
// A face is a handful of features picked from small palettes by hashing
// the pool index, so the pool is fixed without storing anything.

struct Features {
	rgb_color skin, hair, bg;
	int       hairStyle;   // 0 short, 1 long, 2 bun, 3 bald, 4 curly, 5 fringe
	int       extra;       // 0 none, 1 glasses, 2 beard
};

Features FeaturesFor(int index)
{
	static const rgb_color kSkin[] = {
		{ 255, 224, 189, 255 }, { 241, 194, 125, 255 }, { 224, 172, 105, 255 },
		{ 198, 134,  66, 255 }, { 141,  85,  36, 255 }, {  92,  51,  23, 255 },
	};
	static const rgb_color kHair[] = {
		{  40,  30,  25, 255 }, {  90,  60,  40, 255 }, { 160, 110,  60, 255 },
		{ 220, 180,  90, 255 }, { 190,  60,  40, 255 }, { 130, 130, 135, 255 },
	};
	static const rgb_color kBg[] = {
		{ 255, 214, 214, 255 }, { 214, 232, 255, 255 }, { 214, 255, 224, 255 },
		{ 255, 246, 204, 255 }, { 236, 214, 255, 255 }, { 255, 228, 204, 255 },
		{ 255, 214, 240, 255 }, { 208, 240, 245, 255 },
	};
	// Knuth's multiplicative hash spreads consecutive indices so that
	// neighbours in the picker differ in most features.
	const uint32 x = static_cast<uint32>(index) * 2654435761u;
	Features f;
	f.skin      = kSkin[(x >> 0)  % 6];
	f.hairStyle = static_cast<int>((x >> 4)  % 6);
	f.hair      = kHair[(x >> 8)  % 6];
	f.bg        = kBg  [(x >> 12) % 8];
	f.extra     = static_cast<int>((x >> 16) % 3);
	return f;
}

} // namespace


// ---------------------------------------------------------------------------
// Colours
// ---------------------------------------------------------------------------

bool ParseColor(const std::string& spec, rgb_color& out)
{
	if (spec.size() == 7 && spec[0] == '#') {
		char* end = nullptr;
		const long v = std::strtol(spec.c_str() + 1, &end, 16);
		if (end == nullptr || *end != '\0') return false;
		out = { static_cast<uint8>((v >> 16) & 0xFF),
		        static_cast<uint8>((v >>  8) & 0xFF),
		        static_cast<uint8>( v        & 0xFF), 255 };
		return true;
	}
	static const std::map<std::string, rgb_color> named = {
		{ "red",    { 220,  70,  70, 255 } },
		{ "blue",   {  80, 130, 230, 255 } },
		{ "green",  {  70, 180, 100, 255 } },
		{ "yellow", { 230, 190,  50, 255 } },
		{ "purple", { 150,  90, 210, 255 } },
		{ "orange", { 240, 140,  50, 255 } },
		{ "pink",   { 230, 100, 170, 255 } },
		{ "cyan",   {  60, 180, 200, 255 } },
	};
	const auto it = named.find(spec);
	if (it == named.end()) return false;
	out = it->second;
	return true;
}


// ---------------------------------------------------------------------------
// Initials
// ---------------------------------------------------------------------------

void DrawInitials(BView* view, BRect rect, const std::string& name,
                  rgb_color color)
{
	// Inscribe the disc in the square, leaving a hairline so adjacent
	// rows do not touch.
	BRect disc = rect;
	disc.InsetBy(0.5f, 0.5f);
	view->SetHighColor(color);
	view->FillEllipse(disc);

	const std::string initials = namegen::Initials(name);
	if (initials.empty()) return;

	// Initials in bold at roughly half the disc, white on the colour.
	BFont font(be_bold_font);
	font.SetSize(std::max(7.0f, disc.Height() * 0.55f));
	view->SetFont(&font);
	font_height fh;
	font.GetHeight(&fh);
	const float w = font.StringWidth(initials.c_str());
	const float x = disc.left + (disc.Width() - w) / 2.0f;
	const float y = disc.top + (disc.Height() - (fh.ascent + fh.descent)) / 2.0f
	              + fh.ascent;
	view->SetHighColor(255, 255, 255, 255);
	view->SetDrawingMode(B_OP_OVER);
	view->DrawString(initials.c_str(), BPoint(x, y));
	view->SetFont(be_plain_font);
}


// ---------------------------------------------------------------------------
// The pool
// ---------------------------------------------------------------------------

int PoolSize() { return kPoolSize; }

void DrawPoolFace(BView* view, BRect rect, int index)
{
	const Features f = FeaturesFor(index);
	const float s  = rect.Width() + 1.0f;   // side
	const float x0 = rect.left;
	const float y0 = rect.top;
	auto at = [&](float fx, float fy) { return BPoint(x0 + fx * s, y0 + fy * s); };
	auto box = [&](float l, float t, float r, float b) {
		return BRect(x0 + l * s, y0 + t * s, x0 + r * s, y0 + b * s);
	};

	view->SetDrawingMode(B_OP_COPY);
	view->SetHighColor(f.bg);
	view->FillRect(rect);

	// Head: an ellipse a little taller than wide, sitting low so hair has
	// room above. Hair caps are drawn as the top half of a slightly larger
	// ellipse behind it; long hair adds side falls down to the chin.
	const BRect head = box(0.22f, 0.20f, 0.78f, 0.86f);
	const BRect cap  = box(0.18f, 0.12f, 0.82f, 0.62f);

	view->SetHighColor(f.hair);
	switch (f.hairStyle) {
	case 0:   // short
		view->FillArc(cap, 0.0f, 180.0f);
		break;
	case 1:   // long
		view->FillArc(cap, 0.0f, 180.0f);
		view->FillRect(box(0.18f, 0.37f, 0.30f, 0.90f));
		view->FillRect(box(0.70f, 0.37f, 0.82f, 0.90f));
		break;
	case 2:   // bun
		view->FillArc(cap, 0.0f, 180.0f);
		view->FillEllipse(box(0.40f, 0.02f, 0.60f, 0.22f));
		break;
	case 3:   // bald
		break;
	case 4:   // curly: a row of bobbles along the cap
		view->FillArc(cap, 0.0f, 180.0f);
		for (int i = 0; i < 5; ++i) {
			const float cx = 0.24f + i * 0.13f;
			const float cy = 0.17f + (i == 0 || i == 4 ? 0.10f : (i == 1 || i == 3 ? 0.03f : 0.0f));
			view->FillEllipse(box(cx - 0.08f, cy - 0.08f, cx + 0.08f, cy + 0.08f));
		}
		break;
	case 5:   // fringe: cap plus a band across the forehead
		view->FillArc(cap, 0.0f, 180.0f);
		view->FillRect(box(0.24f, 0.30f, 0.76f, 0.40f));
		break;
	}

	view->SetHighColor(f.skin);
	view->FillEllipse(head);
	// Re-cover the fringe band's lower edge so it reads as hair over skin.
	if (f.hairStyle == 5) {
		view->SetHighColor(f.hair);
		view->FillRect(box(0.26f, 0.28f, 0.74f, 0.36f));
	}

	// Eyes, mouth.
	const rgb_color ink = { 45, 35, 35, 255 };
	view->SetHighColor(ink);
	view->FillEllipse(box(0.37f, 0.48f, 0.44f, 0.55f));
	view->FillEllipse(box(0.56f, 0.48f, 0.63f, 0.55f));
	view->SetPenSize(std::max(1.0f, s * 0.03f));
	view->StrokeArc(box(0.42f, 0.58f, 0.58f, 0.74f), 200.0f, 140.0f);

	switch (f.extra) {
	case 1: { // glasses
		view->SetPenSize(std::max(1.0f, s * 0.025f));
		view->StrokeEllipse(box(0.32f, 0.44f, 0.48f, 0.60f));
		view->StrokeEllipse(box(0.52f, 0.44f, 0.68f, 0.60f));
		view->StrokeLine(at(0.48f, 0.52f), at(0.52f, 0.52f));
		break;
	}
	case 2: { // beard: bottom half of a slightly narrower ellipse
		view->SetHighColor(f.hair);
		view->FillArc(box(0.26f, 0.50f, 0.74f, 0.90f), 180.0f, 180.0f);
		// Keep the mouth visible.
		view->SetHighColor(ink);
		view->SetPenSize(std::max(1.0f, s * 0.03f));
		view->StrokeArc(box(0.42f, 0.58f, 0.58f, 0.74f), 200.0f, 140.0f);
		break;
	}
	default:
		break;
	}
	view->SetPenSize(1.0f);
}

BBitmap* RenderPoolFace(int index, float size)
{
	// Render at 4× and scale down: BView's primitives are not antialiased,
	// and a 16 px face drawn directly would be a jagged mess.
	const float big = std::min(256.0f, size * 4.0f);
	const BRect r(0, 0, big - 1, big - 1);
	std::unique_ptr<BBitmap> hi(new BBitmap(r, B_RGBA32, true));
	if (!hi->IsValid()) return nullptr;
	BView* view = new BView(r, "face", B_FOLLOW_NONE, B_WILL_DRAW);
	hi->AddChild(view);
	hi->Lock();
	DrawPoolFace(view, r, index);
	view->Sync();
	hi->Unlock();
	hi->RemoveChild(view);
	delete view;
	return Scaled(hi.get(), size, B_RGBA32);
}

BBitmap* ScaleTo(const BBitmap* src, float size)
{
	return Scaled(src, size, B_RGBA32);
}

std::vector<std::string> UserPictures()
{
	std::vector<std::string> out;
	const std::string dir = paths::ConfigDir() + "/avatars";
	DIR* d = opendir(dir.c_str());
	if (d == nullptr) return out;
	while (const struct dirent* e = readdir(d)) {
		const std::string n = e->d_name;
		if (n.empty() || n[0] == '.') continue;
		out.push_back(dir + "/" + n);
	}
	closedir(d);
	std::sort(out.begin(), out.end());
	return out;
}


// ---------------------------------------------------------------------------
// Assignment
// ---------------------------------------------------------------------------

BBitmap* LoadPicture(const std::string& sessionPath, float size)
{
	if (sessionPath.empty()) return nullptr;
	BNode node(sessionPath.c_str());
	if (node.InitCheck() != B_OK) return nullptr;

	const std::string spec = ReadAvatarAttr(node);
	if (spec.rfind("pool:", 0) == 0) {
		const int index = std::atoi(spec.c_str() + 5);
		if (index >= 0 && index < kPoolSize) return RenderPoolFace(index, size);
		return nullptr;
	}
	if (spec.rfind("file:", 0) == 0) {
		std::unique_ptr<BBitmap> src(BTranslationUtils::GetBitmap(spec.c_str() + 5));
		return Scaled(src.get(), size, B_RGBA32);
	}

	// No claude:avatar: fall back to a picture stored only as the file's
	// icon (a session from before the attribute existed).
	BNodeInfo info(&node);
	if (info.InitCheck() != B_OK) return nullptr;
	BBitmap cmap(BRect(0, 0, 31, 31), B_CMAP8);
	if (!cmap.IsValid() || info.GetIcon(&cmap, B_LARGE_ICON) != B_OK)
		return nullptr;
	return Scaled(&cmap, size, B_RGBA32);
}

bool SetPoolFace(const std::string& sessionPath, int index)
{
	if (sessionPath.empty() || index < 0 || index >= kPoolSize) return false;
	BNode node(sessionPath.c_str());
	if (node.InitCheck() != B_OK) return false;
	const std::string spec = "pool:" + std::to_string(index);
	node.WriteAttr(kAvatarAttr, B_STRING_TYPE, 0, spec.c_str(), spec.size() + 1);
	BNodeInfo info(&node);
	if (info.InitCheck() == B_OK) {
		std::unique_ptr<BBitmap> face(RenderPoolFace(index, 32));
		if (face) StampIcons(info, face.get());
	}
	return true;
}

bool SetPicture(const std::string& sessionPath, const std::string& imagePath)
{
	if (sessionPath.empty() || imagePath.empty()) return false;
	std::unique_ptr<BBitmap> src(BTranslationUtils::GetBitmap(imagePath.c_str()));
	if (!src || !src->IsValid()) return false;

	BNode node(sessionPath.c_str());
	if (node.InitCheck() != B_OK) return false;
	const std::string spec = "file:" + imagePath;
	node.WriteAttr(kAvatarAttr, B_STRING_TYPE, 0, spec.c_str(), spec.size() + 1);
	BNodeInfo info(&node);
	if (info.InitCheck() == B_OK) StampIcons(info, src.get());
	return true;
}

bool ClearPicture(const std::string& sessionPath)
{
	if (sessionPath.empty()) return false;
	BNode node(sessionPath.c_str());
	if (node.InitCheck() != B_OK) return false;
	node.RemoveAttr(kAvatarAttr);
	BNodeInfo info(&node);
	if (info.InitCheck() == B_OK) {
		// A null bitmap removes the attribute.
		info.SetIcon(static_cast<const BBitmap*>(nullptr), B_LARGE_ICON);
		info.SetIcon(static_cast<const BBitmap*>(nullptr), B_MINI_ICON);
	}
	return true;
}

} // namespace avatar
