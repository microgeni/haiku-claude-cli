#ifndef HAIKU_CLAUDE_CLI_TELEGRAM_TEXT_H
#define HAIKU_CLAUDE_CLI_TELEGRAM_TEXT_H

#include <cstddef>
#include <string>
#include <vector>

// Pure text-shaping helpers for the Telegram bridge: splitting a reply into
// messages Telegram will accept, and cutting a string without damaging it.
//
// Separate from telegram.cpp deliberately. That translation unit is the
// network client (libcurl, the API client, the tool registry), which cannot
// be linked into a unit test without dragging most of the program in. The
// rules encoded here — UTF-8 boundaries, Telegram's length cap, code-fence
// balance — are exactly the kind of off-by-one logic that needs tests, so
// they live in a module that has no dependencies at all.
namespace telegram_text {

// Telegram caps a message at 4096 UTF-16 code units. We budget in BYTES,
// which is always a safe proxy: UTF-8 never spends fewer bytes than the same
// text costs in UTF-16 units (ASCII and the whole BMP cost one unit for one
// to three bytes; only astral-plane codepoints cost two units, and those take
// four bytes). So a chunk of this many bytes cannot exceed as many units, and
// the remaining headroom absorbs a re-balanced code fence.
constexpr std::size_t kChunkBudget = 3800;

// The largest index <= pos that does not land inside a multibyte sequence.
//
// Cutting a string at an arbitrary byte offset tears the codepoint that
// straddles it. nlohmann's `replace` error handler then substitutes U+FFFD,
// so the user sees a stray replacement character at every boundary that
// happens to fall on a non-ASCII character.
std::size_t Utf8Floor(const std::string& s, std::size_t pos);

// True when a line opens or closes a fenced code block (``` after optional
// leading whitespace).
bool IsFenceLine(const std::string& line);

// Split `text` into Telegram-sized pieces, breaking at line boundaries where
// possible and never inside a UTF-8 sequence. Returns an empty vector for
// empty input.
//
// Fences are tracked and re-balanced: a chunk that ends inside a code block
// gets a closing ```, and the next chunk reopens one, so each message stands
// on its own instead of leaving a block dangling across a message boundary.
// This matters even though the bridge currently sends without parse_mode (so
// fences are literal text today): an unbalanced fence is what would make
// Telegram reject a whole message once parse_mode is enabled, so getting the
// splitting right first means that change cannot regress it.
std::vector<std::string> SplitForTelegram(const std::string& text);

} // namespace telegram_text

#endif // HAIKU_CLAUDE_CLI_TELEGRAM_TEXT_H
