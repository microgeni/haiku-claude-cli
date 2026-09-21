#ifndef HAIKU_CLAUDE_CLI_AVATAR_H
#define HAIKU_CLAUDE_CLI_AVATAR_H

#include <string>
#include <vector>

#include <GraphicsDefs.h>
#include <Rect.h>

class BBitmap;
class BView;

// avatar — the face of a team member.
//
// A person is assigned a face from a built-in pool when created: simple
// drawn faces (skin tone × hair × colour × background × glasses/beard),
// rendered procedurally at whatever size is asked for, so nothing ships
// as an asset and they stay crisp in the tree. Choose picture… opens a
// picker over that pool plus any images in <ConfigDir>/avatars, or a file
// of the user's own. Initials on a disc in the role colour are the
// fallback for a person with no face.
//
// Storage is a claude:avatar attribute on the session file — "pool:N" or
// "file:<path>" — which is what the tree renders from, AND the file's own
// icon (BNodeInfo, the standard BEOS:*:STD_ICON attributes), so Tracker
// shows the same face on the file. Attributes do not travel through git,
// which is fine: session files never do either.
namespace avatar {

// Draw an initials avatar filling `rect` (square; the disc is inscribed).
void DrawInitials(BView* view, BRect rect, const std::string& name,
                  rgb_color color);

// ── The built-in pool ───────────────────────────────────────────────────
// Faces are numbered 0..PoolSize()-1 and deterministic: "pool:17" looks
// the same on every launch.
int      PoolSize();
void     DrawPoolFace(BView* view, BRect rect, int index);
BBitmap* RenderPoolFace(int index, float size);   // caller owns

// Parse a role colour: "#rrggbb", or one of the colour names Claude Code
// accepts in agent frontmatter. False for anything else (= no colour).
bool ParseColor(const std::string& spec, rgb_color& out);

// Scale any bitmap to `size` px square (bilinear, RGBA). Caller owns.
BBitmap* ScaleTo(const BBitmap* src, float size);

// Images the user has put in <ConfigDir>/avatars (any Translator-readable
// format). Full paths, sorted.
std::vector<std::string> UserPictures();

// ── Assignment ──────────────────────────────────────────────────────────
// The person's face, scaled to `size` px square, or nullptr if none
// (→ initials). Caller owns the bitmap.
BBitmap* LoadPicture(const std::string& sessionPath, float size);

// Give the person face #index from the pool.
bool SetPoolFace(const std::string& sessionPath, int index);

// Give the person the image at `imagePath`. False if it cannot be read.
bool SetPicture(const std::string& sessionPath, const std::string& imagePath);

// Remove any face, reverting to initials.
bool ClearPicture(const std::string& sessionPath);

} // namespace avatar

#endif // HAIKU_CLAUDE_CLI_AVATAR_H
