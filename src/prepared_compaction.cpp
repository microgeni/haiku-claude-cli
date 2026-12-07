#include "prepared_compaction.h"

#include <cstdint>

namespace prepared_compaction {

namespace {

// FNV-1a over a string, folded into a running hash.
void HashInto(std::uint64_t& h, const std::string& s)
{
	for (const unsigned char c : s) {
		h ^= c;
		h *= 1099511628211ULL;
	}
}

// The marker the synchronous /compact uses as the first message, kept
// identical so a prepared compaction is indistinguishable downstream.
constexpr const char* kContextMarker = "[previous conversation context follows]";

} // namespace

bool InPrepareBand(int inputTokens, int window, double triggerRatio,
                   double bandRatio)
{
	if (window <= 0 || triggerRatio <= 0.0) return false;
	if (bandRatio <= 0.0 || bandRatio >= 1.0) return false;

	const double trigger   = window * triggerRatio;
	const double bandStart = trigger * (1.0 - bandRatio);
	return inputTokens >= bandStart && inputTokens < trigger;
}

std::string Fingerprint(const nlohmann::json& messages, std::size_t prefixLen)
{
	if (!messages.is_array() || prefixLen > messages.size()) return {};

	// Hashes role and content of every message in the prefix. This is O(total
	// characters), but it runs twice per compaction at most — once to record
	// and once to check — so robustness is worth more here than shaving a
	// few microseconds off a path that fires every few hundred turns.
	std::uint64_t h = 1469598103934665603ULL;
	HashInto(h, std::to_string(prefixLen));
	for (std::size_t i = 0; i < prefixLen; ++i) {
		const auto& m = messages[i];
		if (!m.is_object()) continue;
		HashInto(h, m.value("role", std::string{}));
		// Content may be a string or an array of blocks (tool_use and
		// friends); dump() covers both without special-casing.
		const auto c = m.find("content");
		if (c != m.end())
			HashInto(h, c->is_string() ? c->get<std::string>() : c->dump());
	}
	return std::to_string(h);
}

bool IsValid(const Prepared& p, const nlohmann::json& messages)
{
	if (!p.ready || p.summary.empty())      return false;
	if (!messages.is_array())               return false;
	if (p.prefixLen == 0)                   return false;
	// A shorter history than the prefix means it was replaced, not appended
	// to — the usual cause being a manual /compact while the pass ran.
	if (p.prefixLen > messages.size())      return false;
	if (Fingerprint(messages, p.prefixLen) != p.fingerprint) return false;

	// The tail must start on a turn boundary. If the first message after the
	// prefix is not a user message, the boundary landed inside a tool round
	// and splicing would emit a tool_result whose tool_use was summarised
	// away; fall back to the synchronous path rather than send that.
	if (p.prefixLen < messages.size()) {
		const auto& head = messages[p.prefixLen];
		if (!head.is_object() || head.value("role", std::string{}) != "user")
			return false;
	}
	return true;
}

nlohmann::json Splice(const Prepared& p, const nlohmann::json& messages)
{
	nlohmann::json out = nlohmann::json::array();
	out.push_back({{"role", "user"},      {"content", kContextMarker}});
	out.push_back({{"role", "assistant"}, {"content", p.summary}});

	if (messages.is_array()) {
		for (std::size_t i = p.prefixLen; i < messages.size(); ++i)
			out.push_back(messages[i]);
	}
	return out;
}

} // namespace prepared_compaction
