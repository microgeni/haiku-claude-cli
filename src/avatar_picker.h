#ifndef HAIKU_CLAUDE_CLI_AVATAR_PICKER_H
#define HAIKU_CLAUDE_CLI_AVATAR_PICKER_H

#include <string>
#include <vector>

#include <View.h>
#include <Window.h>

class BBitmap;

// AvatarPicker — choose a face for a person. A grid of the built-in pool
// (avatar.h) followed by any pictures in <ConfigDir>/avatars, with buttons
// for a file of your own or plain initials.
//
// Posts gui::MSG_AVATAR_PICKED to `target` with "session" (the session
// file path) and one of: int32 "pool", string "file", or bool "clear";
// or gui::MSG_PERSON_PICTURE_FILE with "session" when the user wants a
// file panel. Then quits. The picker never writes anything itself.
class AvatarPicker : public BWindow {
public:
	AvatarPicker(BWindow* target, const std::string& sessionPath);

	void MessageReceived(BMessage* msg) override;

private:
	BWindow*    fTarget = nullptr;
	std::string fSession;
};

// The grid itself: fixed-size cells, one bitmap each, click to choose.
class AvatarGridView : public BView {
public:
	// `files` are the user pictures; the pool comes first automatically.
	explicit AvatarGridView(const std::vector<std::string>& files);
	~AvatarGridView() override;

	void AttachedToWindow() override;
	void FrameResized(float width, float height) override;
	void Draw(BRect updateRect) override;
	void MouseDown(BPoint where) override;
	void GetPreferredSize(float* width, float* height) override;
	BSize MinSize() override;
	BSize PreferredSize() override;

private:
	int32 _CellAt(BPoint where) const;
	// Recompute the column count for the current width and reset the
	// scroll bar to match. The grid reflows rather than holding a fixed
	// width: a fixed one either forces the window wide enough for it or
	// silently clips the columns that do not fit.
	void  _Reflow();

	std::vector<BBitmap*>    fFaces;   // pool then files, owned
	std::vector<std::string> fFiles;   // paths for the file entries
	int32                    fPoolCount = 0;
	int32                    fColumns   = 8;
};

#endif // HAIKU_CLAUDE_CLI_AVATAR_PICKER_H
