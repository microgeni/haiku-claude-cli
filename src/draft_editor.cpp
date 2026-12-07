#include "draft_editor.h"

#include <cctype>

#include "md_text.h"

namespace draft_editor {

namespace {

// Is `c` a UTF-8 continuation byte?
bool IsCont(char c)
{
	return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
}

// Is `c` part of a word, for word-wise erase?
bool IsWordChar(char c)
{
	const auto u = static_cast<unsigned char>(c);
	return u > 0x7f || std::isalnum(u) != 0 || c == '_' || c == '-';
}

} // namespace

std::size_t Draft::CursorCols() const
{
	return md::DisplayCols(fText.substr(0, fCursor));
}

void Draft::Clear()
{
	fText.clear();
	fCursor = 0;
	fEsc    = EscState::kNone;
	fCsi.clear();
}

void Draft::ResetEscape()
{
	fEsc = EscState::kNone;
	fCsi.clear();
}

void Draft::MoveLeft()
{
	if (fCursor == 0) return;
	--fCursor;
	while (fCursor > 0 && IsCont(fText[fCursor])) --fCursor;
}

void Draft::MoveRight()
{
	if (fCursor >= fText.size()) return;
	++fCursor;
	while (fCursor < fText.size() && IsCont(fText[fCursor])) ++fCursor;
}

void Draft::EraseBack()
{
	if (fCursor == 0) return;
	const std::size_t end = fCursor;
	MoveLeft();
	fText.erase(fCursor, end - fCursor);
}

void Draft::EraseForward()
{
	if (fCursor >= fText.size()) return;
	std::size_t end = fCursor + 1;
	while (end < fText.size() && IsCont(fText[end])) ++end;
	fText.erase(fCursor, end - fCursor);
}

void Draft::EraseWordBack()
{
	// Skip any run of separators, then the word itself — the usual
	// readline behaviour, so muscle memory carries over.
	std::size_t at = fCursor;
	while (at > 0) {
		std::size_t prev = at - 1;
		while (prev > 0 && IsCont(fText[prev])) --prev;
		if (IsWordChar(fText[prev])) break;
		at = prev;
	}
	while (at > 0) {
		std::size_t prev = at - 1;
		while (prev > 0 && IsCont(fText[prev])) --prev;
		if (!IsWordChar(fText[prev])) break;
		at = prev;
	}
	fText.erase(at, fCursor - at);
	fCursor = at;
}

Event Draft::Feed(char byte)
{
	const auto c = static_cast<unsigned char>(byte);

	// ── escape-sequence assembly ─────────────────────────────────────
	if (fEsc == EscState::kEsc) {
		if (byte == '[' || byte == 'O') {   // CSI, or SS3 for some keypads
			fEsc = EscState::kCsi;
			fCsi.clear();
			return Event::kNone;
		}
		// A bare ESC, or Alt+key: not something the draft handles.
		fEsc = EscState::kNone;
		fPassThrough = byte;
		return Event::kPassThrough;
	}
	if (fEsc == EscState::kCsi) {
		// Proper CSI grammar (ECMA-48): parameter bytes are 0x30-0x3F,
		// which covers digits, ';' and the private-prefix bytes
		// '<', '=', '>', '?'; intermediate bytes are 0x20-0x2F; the
		// sequence ends at a final byte in 0x40-0x7E.
		//
		// Accepting only digits and ';' was a bug: an SGR mouse report
		// (ESC[<0;1;1M) terminated at the '<', and the remaining
		// "0;1;1M" was then typed into the draft as literal text.
		if (c >= 0x30 && c <= 0x3F) { fCsi.push_back(byte); return Event::kNone; }
		if (c >= 0x20 && c <= 0x2F) { return Event::kNone; }  // intermediate
		fEsc = EscState::kNone;
		// A private-prefixed sequence is a terminal report, never a key.
		if (!fCsi.empty() && (fCsi.front() == '<' || fCsi.front() == '?'))
			return Event::kNone;
		switch (byte) {
			case 'C': MoveRight(); return Event::kChanged;   // right
			case 'D': MoveLeft();  return Event::kChanged;   // left
			case 'H': fCursor = 0; return Event::kChanged;   // home
			case 'F': fCursor = fText.size(); return Event::kChanged; // end
			case '~':
				// ESC[1~ home, ESC[3~ delete, ESC[4~ end.
				if (fCsi == "1" || fCsi == "7") { fCursor = 0; return Event::kChanged; }
				if (fCsi == "4" || fCsi == "8") { fCursor = fText.size(); return Event::kChanged; }
				if (fCsi == "3") { EraseForward(); return Event::kChanged; }
				return Event::kNone;
			default:
				// Up/down (A/B) deliberately do nothing: there is no
				// history here, and silently moving the cursor would be
				// worse than ignoring the key.
				return Event::kNone;
		}
	}

	// ── single bytes ─────────────────────────────────────────────────
	if (byte == '\x1b') { fEsc = EscState::kEsc; return Event::kNone; }

	switch (c) {
		case '\r': case '\n':            // Enter
		case '\t':                       // Tab
			return fText.empty() ? Event::kNone : Event::kSubmit;
		case 0x7f: case 0x08:            // Backspace / DEL
			if (fText.empty()) return Event::kNone;
			EraseBack();
			return Event::kChanged;
		case 0x01: fCursor = 0; return Event::kChanged;              // Ctrl+A
		case 0x05: fCursor = fText.size(); return Event::kChanged;   // Ctrl+E
		case 0x02: MoveLeft();  return Event::kChanged;              // Ctrl+B
		case 0x06: MoveRight(); return Event::kChanged;              // Ctrl+F
		case 0x04:                                                   // Ctrl+D
			if (fText.empty()) return Event::kNone;
			EraseForward();
			return Event::kChanged;
		case 0x0b:                                                   // Ctrl+K
			fText.erase(fCursor);
			return Event::kChanged;
		case 0x15:                                                   // Ctrl+U
			if (fText.empty()) return Event::kCancel;
			Clear();
			return Event::kChanged;
		case 0x17:                                                   // Ctrl+W
			if (fCursor == 0) return Event::kNone;
			EraseWordBack();
			return Event::kChanged;
		default: break;
	}

	// Printable ASCII, and any UTF-8 byte.
	if (c >= 0x20) {
		fText.insert(fCursor, 1, byte);
		++fCursor;
		return Event::kChanged;
	}

	// Remaining control bytes belong to the caller (Esc-cancel,
	// Ctrl+X-amend, Ctrl+C) — the draft must not swallow them.
	fPassThrough = byte;
	return Event::kPassThrough;
}

} // namespace draft_editor
