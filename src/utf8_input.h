#ifndef HAIKU_CLAUDE_CLI_UTF8_INPUT_H
#define HAIKU_CLAUDE_CLI_UTF8_INPUT_H

// utf8_input — assemble the bytes a terminal sends into code points.
//
// libedit takes whatever a custom rl_getc_function returns and uses it
// as one wide character. Handing it the bytes of a UTF-8 sequence one
// at a time therefore does not type the character: in the POSIX locale
// every byte above 0x7F is run as a Meta command ("é" capitalised the
// previous word and typed nothing), and in a UTF-8 locale each byte is
// inserted as its own Latin-1 character. The getc layer has to return
// whole code points, and this is the part of it that decides where one
// ends.
//
// Pure state with no libedit or terminal dependency, so it unit-tests
// directly.
namespace utf8_input {

class Assembler {
public:
	// Feed one byte as read from the tty. Returns true when a code
	// point is complete, with its value in `codePoint`; false when
	// more bytes are needed.
	//
	// Malformed input is dropped rather than passed on: a stray
	// continuation byte, an invalid lead byte, an overlong encoding, a
	// surrogate, or a sequence cut short by a byte that cannot continue
	// it. In the last case the interrupting byte is not lost — it is
	// treated as the start of the next character.
	bool Feed(unsigned char byte, int& codePoint);

	// Forget a partly assembled sequence.
	void Reset();

private:
	int fValue  = 0;  // bits collected so far
	int fNeeded = 0;  // continuation bytes still expected
	int fLength = 0;  // total length of the sequence being assembled
};

} // namespace utf8_input

#endif // HAIKU_CLAUDE_CLI_UTF8_INPUT_H
