#include "input_sanitize.h"

#include <cctype>
#include <string>

namespace input_sanitize {

namespace {

// Does `s` have `prefix` at `i`?
bool At(const std::string& s, std::size_t i, const char* prefix)
{
	for (std::size_t k = 0; prefix[k] != '\0'; ++k) {
		if (i + k >= s.size() || s[i + k] != prefix[k]) return false;
	}
	return true;
}

// Consume a run of digits starting at `i`. Returns how many.
std::size_t Digits(const std::string& s, std::size_t i)
{
	std::size_t n = 0;
	while (i + n < s.size()
	       && std::isdigit(static_cast<unsigned char>(s[i + n])) != 0)
		++n;
	return n;
}

// Try to match "<nums separated by ';'><terminator>" at `i`, where the
// terminator is one of `enders`. Returns the total length consumed, or
// 0 if it does not match. `minFields` guards against treating a lone
// number as a report.
std::size_t NumericSeq(const std::string& s, std::size_t i,
                       const char* enders, int minFields)
{
	std::size_t p      = i;
	int         fields = 0;
	while (true) {
		const std::size_t d = Digits(s, p);
		if (d == 0) return 0;
		p += d;
		++fields;
		if (p < s.size() && s[p] == ';') { ++p; continue; }
		break;
	}
	if (fields < minFields || p >= s.size()) return 0;
	for (std::size_t k = 0; enders[k] != '\0'; ++k) {
		if (s[p] == enders[k]) return (p + 1) - i;
	}
	return 0;
}

// Length of a terminal report starting at `i`, or 0 if there is none.
// `mouse` is set when the match was a mouse report.
std::size_t ReportAt(const std::string& s, std::size_t i, bool& mouse)
{
	mouse = false;

	// Both the real escape byte and the visible "^[" form that turns up
	// once a filter has eaten the ESC.
	std::size_t head = 0;
	if (At(s, i, "\x1b["))     head = 2;
	else if (At(s, i, "^[["))  head = 3;

	if (head != 0) {
		const std::size_t body = i + head;
		// Focus in / focus out: a bare letter, no parameters.
		if (body < s.size() && (s[body] == 'I' || s[body] == 'O'))
			return head + 1;
		// SGR mouse: ESC[<b;x;yM — note the literal '<'.
		if (body < s.size() && s[body] == '<') {
			const std::size_t n = NumericSeq(s, body + 1, "Mm", 3);
			if (n != 0) { mouse = true; return head + 1 + n; }
		}
		// CPR: ESC[row;colR.
		const std::size_t cpr = NumericSeq(s, body, "R", 2);
		if (cpr != 0) return head + cpr;
		return 0;
	}

	// Bare mouse fragment: "<b;x;yM" with ESC and '[' both lost.
	if (s[i] == '<') {
		const std::size_t n = NumericSeq(s, i + 1, "Mm", 3);
		if (n != 0) { mouse = true; return 1 + n; }
	}
	return 0;
}

} // namespace

std::string StripTerminalReports(const std::string& text, bool* sawMouse)
{
	if (sawMouse != nullptr) *sawMouse = false;
	if (text.empty()) return text;

	std::string out;
	out.reserve(text.size());
	for (std::size_t i = 0; i < text.size();) {
		bool              mouse = false;
		const std::size_t len   = ReportAt(text, i, mouse);
		if (len != 0) {
			if (mouse && sawMouse != nullptr) *sawMouse = true;
			i += len;
			continue;
		}
		out += text[i++];
	}
	return out;
}

bool IsEffectivelyEmpty(const std::string& text)
{
	const std::string cleaned = StripTerminalReports(text);
	for (const char ch : cleaned) {
		if (std::isspace(static_cast<unsigned char>(ch)) == 0) return false;
	}
	return true;
}

} // namespace input_sanitize
