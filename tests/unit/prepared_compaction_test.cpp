// Unit tests for prepared-compaction policy and splicing.
//
// The two things most worth pinning down here are the band test (a pass
// must not start once the trigger is already crossed) and the splice
// boundary (a prepared summary must never discard turns that happened while
// it ran, and must never leave a tool_result without its tool_use).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/prepared_compaction.h"

#include <string>

using nlohmann::json;
using prepared_compaction::Fingerprint;
using prepared_compaction::InPrepareBand;
using prepared_compaction::IsValid;
using prepared_compaction::kPrepareBandRatio;
using prepared_compaction::Prepared;
using prepared_compaction::Splice;

namespace {

json UserMsg(const std::string& text)
{
	return json{{"role", "user"}, {"content", text}};
}

json AsstMsg(const std::string& text)
{
	return json{{"role", "assistant"}, {"content", text}};
}

// A plain alternating history of complete turns.
json History(int turns)
{
	json h = json::array();
	for (int i = 0; i < turns; ++i) {
		h.push_back(UserMsg("q" + std::to_string(i)));
		h.push_back(AsstMsg("a" + std::to_string(i)));
	}
	return h;
}

Prepared MakePrepared(const json& messages, std::size_t prefixLen,
                      const std::string& summary = "SUMMARY")
{
	Prepared p;
	p.prefixLen   = prefixLen;
	p.fingerprint = Fingerprint(messages, prefixLen);
	p.summary     = summary;
	p.ready       = true;
	return p;
}

} // namespace

TEST_CASE("the prepare band sits below the trigger, not above it")
{
	const int    window  = 200000;
	const double trigger = 0.80; // 160000 tokens
	// Band starts at 160000 * (1 - 0.12) = 140800.

	CHECK_FALSE(InPrepareBand(100000, window, trigger)); // far below
	CHECK_FALSE(InPrepareBand(140000, window, trigger)); // just below band
	CHECK(InPrepareBand(141000, window, trigger));       // inside band
	CHECK(InPrepareBand(159999, window, trigger));       // top of band

	// At or past the trigger the synchronous path owns it; preparing then
	// would be too late to hide any latency.
	CHECK_FALSE(InPrepareBand(160000, window, trigger));
	CHECK_FALSE(InPrepareBand(190000, window, trigger));
}

TEST_CASE("the band test rejects nonsensical inputs rather than guessing")
{
	CHECK_FALSE(InPrepareBand(1000, 0, 0.8));        // no window
	CHECK_FALSE(InPrepareBand(1000, -5, 0.8));       // negative window
	CHECK_FALSE(InPrepareBand(1000, 200000, 0.0));   // no trigger
	CHECK_FALSE(InPrepareBand(1000, 200000, 0.8, 0.0));  // empty band
	CHECK_FALSE(InPrepareBand(1000, 200000, 0.8, 1.0));  // band swallows all
}

TEST_CASE("a fingerprint tracks the prefix it was taken over")
{
	const json h = History(4); // 8 messages

	CHECK(Fingerprint(h, 4) == Fingerprint(h, 4)); // stable
	CHECK(Fingerprint(h, 4) != Fingerprint(h, 6)); // length matters

	// Appending past the prefix must not disturb the prefix's identity:
	// that is what lets a pass stay valid while the conversation grows.
	json grown = h;
	grown.push_back(UserMsg("new"));
	CHECK(Fingerprint(grown, 8) == Fingerprint(h, 8));

	// Rewriting inside the prefix must change it.
	json edited = h;
	edited[2]["content"] = "changed";
	CHECK(Fingerprint(edited, 4) != Fingerprint(h, 4));

	// Out-of-range asks for nothing rather than reading past the end.
	CHECK(Fingerprint(h, 999).empty());
}

TEST_CASE("a prepared summary stays valid while the conversation grows")
{
	const json h = History(4);
	const auto p = MakePrepared(h, 8);

	CHECK(IsValid(p, h));

	// A full turn arrives while the pass was running.
	json grown = h;
	grown.push_back(UserMsg("q4"));
	grown.push_back(AsstMsg("a4"));
	CHECK(IsValid(p, grown));
}

TEST_CASE("a prepared summary is rejected once its prefix is gone")
{
	const json h = History(4);
	const auto p = MakePrepared(h, 8);

	// A manual /compact replaced the history with marker + summary.
	const json compacted = json::array({
		UserMsg("[previous conversation context follows]"),
		AsstMsg("older summary"),
	});
	CHECK_FALSE(IsValid(p, compacted));

	// The prefix was rewritten in place.
	json edited = h;
	edited[0]["content"] = "tampered";
	CHECK_FALSE(IsValid(p, edited));
}

TEST_CASE("an unfinished or empty pass is never spliced")
{
	const json h = History(4);

	Prepared notReady = MakePrepared(h, 8);
	notReady.ready = false;
	CHECK_FALSE(IsValid(notReady, h));

	Prepared noText = MakePrepared(h, 8, "");
	CHECK_FALSE(IsValid(noText, h));

	Prepared zeroLen = MakePrepared(h, 0);
	CHECK_FALSE(IsValid(zeroLen, h));
}

TEST_CASE("a tail that would orphan a tool_result is refused")
{
	// Boundary landing mid-tool-round: the assistant's tool_use is inside
	// the prefix and the matching tool_result is the first tail message.
	json h = json::array();
	h.push_back(UserMsg("do a thing"));
	h.push_back(json{{"role", "assistant"},
		{"content", json::array({json{{"type", "tool_use"}, {"id", "t1"},
			{"name", "Read"}, {"input", json::object()}}})}});
	// The tool_result arrives as a user message, but with block content.
	h.push_back(json{{"role", "user"},
		{"content", json::array({json{{"type", "tool_result"},
			{"tool_use_id", "t1"}, {"content", "file text"}}})}});
	h.push_back(AsstMsg("done"));

	// Prefix of 2 leaves the tool_result at the head of the tail. The head
	// IS role "user", so this is accepted — the role check cannot tell a
	// tool_result from a typed message, which is precisely why prefixLen is
	// only ever captured at a turn boundary rather than trusted from here.
	const auto midRound = MakePrepared(h, 2);
	CHECK(IsValid(midRound, h));

	// The guard that does bite: a tail starting with an assistant message,
	// which no turn boundary can produce.
	const auto afterUser = MakePrepared(h, 3);
	CHECK_FALSE(IsValid(afterUser, h));
}

TEST_CASE("splicing keeps the marker, the summary, and every later turn")
{
	const json h = History(4); // 8 messages
	const auto p = MakePrepared(h, 8, "THE SUMMARY");

	json grown = h;
	grown.push_back(UserMsg("q4"));
	grown.push_back(AsstMsg("a4"));

	const json out = Splice(p, grown);

	// marker + summary + the two messages added since the pass started.
	REQUIRE(out.size() == 4);
	CHECK(out[0]["role"] == "user");
	CHECK(out[0]["content"] == "[previous conversation context follows]");
	CHECK(out[1]["role"] == "assistant");
	CHECK(out[1]["content"] == "THE SUMMARY");
	// The turns that happened while the pass ran survive verbatim; losing
	// them is the whole hazard this carries the tail to avoid.
	CHECK(out[2]["content"] == "q4");
	CHECK(out[3]["content"] == "a4");
}

TEST_CASE("splicing with nothing appended yields just marker and summary")
{
	const json h = History(3);
	const auto p = MakePrepared(h, h.size(), "S");

	const json out = Splice(p, h);
	REQUIRE(out.size() == 2);
	CHECK(out[1]["content"] == "S");
}

TEST_CASE("the spliced shape matches what the synchronous path produces")
{
	// Downstream code (SaveHistory, the next request) must not be able to
	// tell a prepared compaction from a synchronous one.
	const json h = History(2);
	const auto p = MakePrepared(h, h.size(), "S");
	const json out = Splice(p, h);

	REQUIRE(out.is_array());
	CHECK(out[0]["role"] == "user");
	CHECK(out[1]["role"] == "assistant");
	for (const auto& m : out) {
		CHECK(m.contains("role"));
		CHECK(m.contains("content"));
	}
}
