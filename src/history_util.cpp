#include "history_util.h"

#include <string>
#include <vector>

namespace config {

namespace {

// ASCII whitespace, matching what the API treats as blank.
const char* const kBlank = " \t\r\n\f\v";

// Placeholder for a message whose content would otherwise be empty.
const char* const kNoContent = "(no content)";

// Placeholder for a tool that produced no output at all.
const char* const kNoOutput = "(no output)";

bool IsBlank(const std::string& s) {
	return s.find_first_not_of(kBlank) == std::string::npos;
}

// Ensure a tool_result block carries something the API will accept. Its
// content may be a plain string or an array of blocks; both forms fall
// back to the "(no output)" marker when nothing survives.
void RepairToolResult(json& block) {
	auto it = block.find("content");
	if (it == block.end() || it->is_null()) {
		block["content"] = kNoOutput;
		return;
	}
	if (it->is_string()) {
		if (IsBlank(it->get<std::string>())) *it = kNoOutput;
		return;
	}
	if (!it->is_array()) return;

	json kept = json::array();
	for (const auto& inner : *it) {
		if (inner.is_object() && inner.value("type", "") == "text"
		    && IsBlank(inner.value("text", std::string{})))
			continue;
		kept.push_back(inner);
	}
	if (kept.empty())
		kept.push_back({{"type", "text"}, {"text", kNoOutput}});
	*it = std::move(kept);
}

} // namespace

json CapHistoryMessages(const json& messages, size_t cap) {
	if (!messages.is_array() || messages.size() <= cap)
		return messages;
	size_t start = messages.size() - cap;
	auto leadsWithToolResult = [](const json& msg) -> bool {
		if (msg.value("role", "") != "user") return false;
		if (!msg.contains("content") || !msg["content"].is_array()) return false;
		if (msg["content"].empty()) return false;
		return msg["content"][0].value("type", "") == "tool_result";
	};
	while (start < messages.size() && leadsWithToolResult(messages[start]))
		++start;
	json capped = json::array();
	for (size_t i = start; i < messages.size(); ++i)
		capped.push_back(messages[i]);
	return capped;
}

json RepairEmptyTextBlocks(const json& messages) {
	if (!messages.is_array()) return messages;

	json out = json::array();
	for (const auto& msg : messages) {
		if (!msg.is_object() || !msg.contains("content")) {
			out.push_back(msg);
			continue;
		}

		json m = msg;
		json& content = m["content"];

		if (content.is_string()) {
			if (IsBlank(content.get<std::string>())) content = kNoContent;
		} else if (content.is_array()) {
			json kept = json::array();
			for (const auto& block : content) {
				if (!block.is_object()) {
					kept.push_back(block);
					continue;
				}
				const std::string type = block.value("type", "");
				if (type == "text") {
					// Drop the block entirely; a sibling tool_use or
					// image usually carries the real payload.
					if (IsBlank(block.value("text", std::string{})))
						continue;
					kept.push_back(block);
				} else if (type == "tool_result") {
					json repaired = block;
					RepairToolResult(repaired);
					kept.push_back(std::move(repaired));
				} else {
					kept.push_back(block);
				}
			}
			if (kept.empty())
				kept.push_back({{"type", "text"}, {"text", kNoContent}});
			content = std::move(kept);
		} else if (content.is_null()) {
			content = kNoContent;
		}

		out.push_back(std::move(m));
	}
	return out;
}

namespace {

// The first message of a compacted history (commands.cpp, chat_session.cpp,
// prepared_compaction.cpp all use this exact text).
const char* const kContextMarker = "[previous conversation context follows]";

// Cut `s` to at most `cap` bytes without splitting a UTF-8 sequence (a
// split one would make json::dump() throw), and say how much was cut.
std::string CutUtf8(const std::string& s, size_t cap) {
	if (s.size() <= cap) return s;
	size_t end = cap;
	while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80)
		--end;
	return s.substr(0, end) + "\n[... "
		+ std::to_string(s.size() - end) + " bytes cut for the summary]";
}

json ShrinkToolResultContent(const json& content, size_t blockCap) {
	if (content.is_string())
		return CutUtf8(content.get<std::string>(), blockCap);
	if (!content.is_array()) return content;
	json out = json::array();
	for (const auto& inner : content) {
		if (!inner.is_object()) { out.push_back(inner); continue; }
		const std::string type = inner.value("type", "");
		if (type == "text") {
			json t = inner;
			t["text"] = CutUtf8(inner.value("text", std::string{}), blockCap);
			out.push_back(std::move(t));
		} else if (type == "image") {
			out.push_back({{"type", "text"}, {"text", "[image omitted]"}});
		} else {
			out.push_back(inner);
		}
	}
	return out;
}

json ShrinkMessage(const json& msg, size_t blockCap, size_t textCap) {
	if (!msg.is_object() || !msg.contains("content")) return msg;
	json m = msg;
	json& content = m["content"];
	if (content.is_string()) {
		content = CutUtf8(content.get<std::string>(), textCap);
		return m;
	}
	if (!content.is_array()) return m;

	json kept = json::array();
	for (const auto& block : content) {
		if (!block.is_object()) { kept.push_back(block); continue; }
		const std::string type = block.value("type", "");
		if (type == "thinking" || type == "redacted_thinking") continue;
		json b = block;
		if (type == "text") {
			b["text"] = CutUtf8(block.value("text", std::string{}), textCap);
		} else if (type == "tool_use") {
			const json input = block.value("input", json::object());
			const std::string dumped =
				input.dump(-1, ' ', false, json::error_handler_t::replace);
			if (dumped.size() > blockCap)
				b["input"] = {{"truncated_input", CutUtf8(dumped, blockCap)}};
		} else if (type == "tool_result") {
			if (block.contains("content"))
				b["content"] = ShrinkToolResultContent(block["content"], blockCap);
		} else if (type == "image") {
			b = {{"type", "text"}, {"text", "[image omitted]"}};
		}
		kept.push_back(std::move(b));
	}
	content = std::move(kept);
	return m;
}

size_t JsonBytes(const json& j) {
	return j.dump(-1, ' ', false, json::error_handler_t::replace).size();
}

// A safe first message for a history tail: a user turn that does not lead
// with a tool_result (whose tool_use would have been cut away).
bool IsCleanUserStart(const json& msg) {
	if (!msg.is_object() || msg.value("role", "") != "user") return false;
	const auto it = msg.find("content");
	if (it == msg.end() || !it->is_array() || it->empty()) return true;
	return (*it)[0].value("type", "") != "tool_result";
}

} // namespace

json ShrinkForSummary(const json& messages, size_t byteBudget,
                      size_t blockCap, size_t textCap) {
	if (!messages.is_array()) return messages;

	json shrunk = json::array();
	for (const auto& msg : messages)
		shrunk.push_back(ShrinkMessage(msg, blockCap, textCap));
	// Dropping thinking can leave an assistant turn with no content.
	shrunk = RepairEmptyTextBlocks(shrunk);

	std::vector<size_t> sizes;
	sizes.reserve(shrunk.size());
	size_t total = 2;  // "[]"
	for (const auto& m : shrunk) {
		sizes.push_back(JsonBytes(m) + 1);
		total += sizes.back();
	}
	if (total <= byteBudget) return shrunk;

	// Keep a leading summary pair from an earlier compaction.
	size_t keepHead = 0;
	if (shrunk.size() >= 2 && shrunk[0].value("role", "") == "user"
	    && shrunk[0]["content"].is_string()
	    && shrunk[0]["content"].get<std::string>() == kContextMarker
	    && shrunk[1].value("role", "") == "assistant")
		keepHead = 2;

	// Drop the oldest messages after the head until under budget, then move
	// forward to a clean turn boundary.
	size_t start = keepHead;
	while (start < shrunk.size() && total > byteBudget)
		total -= sizes[start++];
	while (start < shrunk.size() && !IsCleanUserStart(shrunk[start]))
		++start;
	// Everything was cut: keep the last clean turn anyway, so there is still
	// something to summarise. The request may then be over the budget,
	// but never shorter than the newest turn.
	if (start >= shrunk.size()) {
		start = shrunk.size();
		while (start > keepHead && !IsCleanUserStart(shrunk[start - 1]))
			--start;
		if (start > keepHead) --start;
		else start = shrunk.size();
	}

	json out = json::array();
	for (size_t i = 0; i < keepHead; ++i) out.push_back(shrunk[i]);
	for (size_t i = start; i < shrunk.size(); ++i) out.push_back(shrunk[i]);
	return out;
}

} // namespace config
