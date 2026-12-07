#include "utf8_input.h"

namespace utf8_input {

namespace {

// The smallest code point a sequence of `length` bytes may encode.
// Anything below it is an overlong encoding.
int MinimumFor(int length)
{
	switch (length) {
		case 2:  return 0x80;
		case 3:  return 0x800;
		default: return 0x10000;
	}
}

} // namespace

void Assembler::Reset()
{
	fValue  = 0;
	fNeeded = 0;
	fLength = 0;
}

bool Assembler::Feed(unsigned char byte, int& codePoint)
{
	if (fNeeded > 0) {
		if ((byte & 0xC0) == 0x80) {
			fValue = (fValue << 6) | (byte & 0x3F);
			if (--fNeeded > 0) return false;

			const int value  = fValue;
			const int length = fLength;
			Reset();
			const bool surrogate = value >= 0xD800 && value <= 0xDFFF;
			if (value < MinimumFor(length) || value > 0x10FFFF || surrogate)
				return false;
			codePoint = value;
			return true;
		}
		// Cut short. Drop what was collected and let this byte start
		// over below, so a key pressed after a truncated sequence is
		// not swallowed with it.
		Reset();
	}

	if (byte < 0x80) {
		codePoint = byte;
		return true;
	}
	if (byte >= 0xC2 && byte <= 0xDF) {
		fValue = byte & 0x1F; fNeeded = 1; fLength = 2;
	} else if (byte >= 0xE0 && byte <= 0xEF) {
		fValue = byte & 0x0F; fNeeded = 2; fLength = 3;
	} else if (byte >= 0xF0 && byte <= 0xF4) {
		fValue = byte & 0x07; fNeeded = 3; fLength = 4;
	}
	// Anything else is a stray continuation byte or a lead byte UTF-8
	// never uses (0xC0, 0xC1, 0xF5 and up): dropped.
	return false;
}

} // namespace utf8_input
