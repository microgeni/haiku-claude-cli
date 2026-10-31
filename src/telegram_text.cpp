#include "telegram_text.h"

namespace telegram_text {

namespace {

// A UTF-8 continuation byte is 10xxxxxx.
inline bool IsUtf8Cont(unsigned char b) {
	return (b & 0xC0) == 0x80;
}

} // namespace

std::size_t Utf8Floor(const std::string& s, std::size_t pos) {
	if (pos >= s.size()) return s.size();
	while (pos > 0 && IsUtf8Cont(static_cast<unsigned char>(s[pos])))
		--pos;
	return pos;
}

bool IsFenceLine(const std::string& line) {
	const std::size_t i = line.find_first_not_of(" \t");
	if (i == std::string::npos) return false;
	return line.size() - i >= 3 && line.compare(i, 3, "```") == 0;
}

std::vector<std::string> SplitForTelegram(const std::string& text) {
	std::vector<std::string> out;
	if (text.empty()) return out;

	std::string cur;
	bool        inFence = false; // fence state at the end of `cur`

	// Emit `cur`, closing an open fence, and reopen it on the next chunk.
	const auto flush = [&]() {
		if (cur.empty()) return;
		out.push_back(inFence ? cur + "\n```" : cur);
		cur = inFence ? "```\n" : std::string{};
	};

	std::size_t i = 0;
	while (i < text.size()) {
		const std::size_t nl    = text.find('\n', i);
		const bool        hasNl = (nl != std::string::npos);
		std::string       line  =
			text.substr(i, hasNl ? nl - i + 1 : std::string::npos);
		i = hasNl ? nl + 1 : text.size();

		// A single line longer than the budget cannot be kept whole, so it is
		// broken on UTF-8 boundaries until the remainder fits.
		while (line.size() > kChunkBudget) {
			if (!cur.empty()) flush();
			const std::size_t room = kChunkBudget - cur.size();
			std::size_t       take = Utf8Floor(line, room);
			// Utf8Floor only reaches 0 on malformed input; take the raw room
			// rather than loop forever making no progress.
			if (take == 0) take = room;
			cur += line.substr(0, take);
			line.erase(0, take);
			flush();
		}

		if (!cur.empty() && cur.size() + line.size() > kChunkBudget) flush();
		cur += line;
		if (IsFenceLine(line)) inFence = !inFence;
	}

	// Final piece: close a dangling fence, but do not reopen one.
	if (!cur.empty()) out.push_back(inFence ? cur + "\n```" : cur);
	return out;
}

} // namespace telegram_text
