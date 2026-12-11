// Unit tests for config::CapHistoryMessages — the pure rolling-history cap.
// Ensures a saved history file can't grow without bound and that a capped
// (resumed) conversation always starts on a valid turn boundary, i.e. never
// with an orphaned tool_result whose matching tool_use was dropped.
//
// Build: see the `test-unit` target in the top-level Makefile.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/history_util.h"

using config::CapHistoryMessages;
using nlohmann::json;

namespace {

// A plain user text message.
json userMsg(const std::string& text) {
	return json{{"role", "user"}, {"content", text}};
}

// An assistant text message.
json asstMsg(const std::string& text) {
	return json{{"role", "assistant"}, {"content", text}};
}

// A user message whose content array leads with a tool_result block.
json toolResultMsg(const std::string& id) {
	return json{
		{"role", "user"},
		{"content", json::array({
			{{"type", "tool_result"}, {"tool_use_id", id}, {"content", "ok"}},
		})},
	};
}

} // namespace

TEST_CASE("under the cap: array is returned unchanged") {
	json msgs = json::array({ userMsg("a"), asstMsg("b"), userMsg("c") });
	json out = CapHistoryMessages(msgs, 10);
	CHECK(out == msgs);
}

TEST_CASE("exactly at the cap: unchanged") {
	json msgs = json::array({ userMsg("a"), asstMsg("b") });
	CHECK(CapHistoryMessages(msgs, 2) == msgs);
}

TEST_CASE("over the cap: keeps the last N, drops the oldest") {
	json msgs = json::array({
		userMsg("1"), asstMsg("2"), userMsg("3"), asstMsg("4"), userMsg("5"),
	});
	json out = CapHistoryMessages(msgs, 2);
	REQUIRE(out.size() == 2);
	CHECK(out[0]["content"] == "4");
	CHECK(out[1]["content"] == "5");
}

TEST_CASE("leading orphaned tool_result is skipped past the boundary") {
	// With cap=2 the window would start at the tool_result user turn,
	// whose matching tool_use (in the dropped assistant turn) is gone.
	// CapHistoryMessages must advance past it so the survivor starts clean.
	json msgs = json::array({
		userMsg("ask"),        // 0 (dropped)
		asstMsg("tool_use"),   // 1 (dropped — held the tool_use block)
		toolResultMsg("t1"),   // 2 (would be first survivor, but orphaned)
		asstMsg("answer"),     // 3
	});
	json out = CapHistoryMessages(msgs, 2);
	// The orphaned tool_result at index 2 is skipped; only index 3 remains.
	REQUIRE(out.size() == 1);
	CHECK(out[0]["role"] == "assistant");
	CHECK(out[0]["content"] == "answer");
}

TEST_CASE("a normal user turn at the boundary is NOT skipped") {
	json msgs = json::array({
		userMsg("1"), asstMsg("2"), userMsg("3"), asstMsg("4"),
	});
	json out = CapHistoryMessages(msgs, 2);
	REQUIRE(out.size() == 2);
	CHECK(out[0]["content"] == "3");   // plain user turn survives
	CHECK(out[1]["content"] == "4");
}

TEST_CASE("non-array input is returned unchanged") {
	json obj = json{{"role", "user"}, {"content", "x"}};
	CHECK(CapHistoryMessages(obj, 5) == obj);
	json nul = json();
	CHECK(CapHistoryMessages(nul, 5) == nul);
}

TEST_CASE("cap of zero collapses to an empty (but valid) array") {
	json msgs = json::array({ userMsg("a"), asstMsg("b") });
	json out = CapHistoryMessages(msgs, 0);
	CHECK(out.is_array());
	CHECK(out.empty());
}

// ---------------------------------------------------------------------------
// RepairEmptyTextBlocks — no content block may be empty or whitespace-only,
// or the Messages API rejects the whole request with HTTP 400.
// ---------------------------------------------------------------------------

using config::RepairEmptyTextBlocks;

TEST_CASE("whitespace-only string content becomes a placeholder") {
	json msgs = json::array({ userMsg("   \n\t ") });
	json out = RepairEmptyTextBlocks(msgs);
	CHECK(out[0]["content"] == "(no content)");
}

TEST_CASE("well-formed messages are returned untouched") {
	json msgs = json::array({ userMsg("hello"), asstMsg("hi") });
	CHECK(RepairEmptyTextBlocks(msgs) == msgs);
}

TEST_CASE("an empty text block beside a tool_use is dropped, tool_use kept") {
	json msgs = json::array({{
		{"role", "assistant"},
		{"content", json::array({
			{{"type", "text"}, {"text", "\n"}},
			{{"type", "tool_use"}, {"id", "t1"}, {"name", "Bash"},
			 {"input", json::object()}},
		})},
	}});
	json out = RepairEmptyTextBlocks(msgs);
	REQUIRE(out[0]["content"].size() == 1);
	CHECK(out[0]["content"][0]["type"] == "tool_use");
	CHECK(out[0]["content"][0]["id"] == "t1");
}

TEST_CASE("an empty tool_result gets the (no output) marker") {
	json msgs = json::array({{
		{"role", "user"},
		{"content", json::array({
			{{"type", "tool_result"}, {"tool_use_id", "t1"}, {"content", "  "}},
		})},
	}});
	json out = RepairEmptyTextBlocks(msgs);
	CHECK(out[0]["content"][0]["content"] == "(no output)");
	CHECK(out[0]["content"][0]["tool_use_id"] == "t1");
}

TEST_CASE("a tool_result with missing or null content is repaired") {
	json msgs = json::array({{
		{"role", "user"},
		{"content", json::array({
			{{"type", "tool_result"}, {"tool_use_id", "t1"}},
			{{"type", "tool_result"}, {"tool_use_id", "t2"}, {"content", json()}},
		})},
	}});
	json out = RepairEmptyTextBlocks(msgs);
	CHECK(out[0]["content"][0]["content"] == "(no output)");
	CHECK(out[0]["content"][1]["content"] == "(no output)");
}

TEST_CASE("a tool_result whose content is a block array is repaired in place") {
	json msgs = json::array({{
		{"role", "user"},
		{"content", json::array({
			{{"type", "tool_result"}, {"tool_use_id", "t1"},
			 {"content", json::array({ {{"type", "text"}, {"text", " "}} })}},
		})},
	}});
	json out = RepairEmptyTextBlocks(msgs);
	const json& inner = out[0]["content"][0]["content"];
	REQUIRE(inner.size() == 1);
	CHECK(inner[0]["text"] == "(no output)");
}

TEST_CASE("an array emptied by the repair gets a placeholder text block") {
	json msgs = json::array({{
		{"role", "assistant"},
		{"content", json::array({ {{"type", "text"}, {"text", ""}} })},
	}});
	json out = RepairEmptyTextBlocks(msgs);
	REQUIRE(out[0]["content"].size() == 1);
	CHECK(out[0]["content"][0]["type"] == "text");
	CHECK(out[0]["content"][0]["text"] == "(no content)");
}

TEST_CASE("image blocks survive an empty sibling text block") {
	json msgs = json::array({{
		{"role", "user"},
		{"content", json::array({
			{{"type", "text"}, {"text", ""}},
			{{"type", "image"}, {"source", {{"type", "base64"}}}},
		})},
	}});
	json out = RepairEmptyTextBlocks(msgs);
	REQUIRE(out[0]["content"].size() == 1);
	CHECK(out[0]["content"][0]["type"] == "image");
}

TEST_CASE("non-array input is returned unchanged by the repair") {
	json nul = json();
	CHECK(RepairEmptyTextBlocks(nul) == nul);
}

// ── ShrinkForSummary ────────────────────────────────────────────────────
// /compact sends the whole history; these pin down that the shrunk copy
// fits, keeps tool pairing valid, and never emits invalid UTF-8.

using config::ShrinkForSummary;

namespace {

json thinkingToolTurn(const std::string& id, size_t inputBytes,
                      size_t resultBytes) {
	return json::array({
		{{"role", "assistant"}, {"content", json::array({
			{{"type", "thinking"}, {"thinking", std::string(5000, 't')},
			 {"signature", std::string(500, 's')}},
			{{"type", "tool_use"}, {"id", id}, {"name", "Write"},
			 {"input", {{"content", std::string(inputBytes, 'w')}}}},
		})}},
		{{"role", "user"}, {"content", json::array({
			{{"type", "tool_result"}, {"tool_use_id", id},
			 {"content", std::string(resultBytes, 'r')}},
		})}},
	});
}

size_t bytes(const json& j) { return j.dump().size(); }

} // namespace

TEST_CASE("shrink: under budget only drops thinking and caps payloads") {
	json h = json::array({userMsg("do it")});
	for (const auto& m : thinkingToolTurn("t1", 10, 10)) h.push_back(m);
	h.push_back(asstMsg("done"));
	json out = ShrinkForSummary(h, 1 << 20);
	REQUIRE(out.size() == h.size());
	// thinking gone, tool_use kept
	REQUIRE(out[1]["content"].size() == 1);
	CHECK(out[1]["content"][0]["type"] == "tool_use");
	CHECK(out[1]["content"][0]["input"]["content"] == std::string(10, 'w'));
	CHECK(out[2]["content"][0]["content"] == std::string(10, 'r'));
}

TEST_CASE("shrink: an assistant turn of only thinking gets placeholder text") {
	json h = json::array({
		userMsg("q"),
		{{"role", "assistant"}, {"content", json::array({
			{{"type", "thinking"}, {"thinking", "hmm"}, {"signature", "x"}},
		})}},
	});
	json out = ShrinkForSummary(h, 1 << 20);
	REQUIRE(out[1]["content"].size() == 1);
	CHECK(out[1]["content"][0]["type"] == "text");
	CHECK(out[1]["content"][0]["text"] == "(no content)");
}

TEST_CASE("shrink: big tool payloads are capped and marked") {
	json h = json::array({userMsg("q")});
	for (const auto& m : thinkingToolTurn("t1", 50000, 50000)) h.push_back(m);
	json out = ShrinkForSummary(h, 1 << 20, 2000, 8000);
	const json& use = out[1]["content"][0];
	CHECK(use["id"] == "t1");
	CHECK(use["input"].contains("truncated_input"));
	CHECK(use["input"]["truncated_input"].get<std::string>().size() < 2100);
	const std::string res = out[2]["content"][0]["content"];
	CHECK(res.size() < 2100);
	CHECK(res.find("bytes cut for the summary") != std::string::npos);
}

TEST_CASE("shrink: cuts never split a UTF-8 sequence") {
	std::string s;
	for (int i = 0; i < 3000; ++i) s += "\xC3\xA5";  // 'å', 2 bytes each
	json h = json::array({userMsg("x" + s)});         // odd offset
	json out = ShrinkForSummary(h, 1 << 20, 2000, 1001);
	CHECK_NOTHROW(out.dump());
	CHECK(out[0]["content"].get<std::string>().size() < 1100);
}

TEST_CASE("shrink: images become a text placeholder") {
	json h = json::array({
		{{"role", "user"}, {"content", json::array({
			{{"type", "text"}, {"text", "look"}},
			{{"type", "image"}, {"source", {{"type", "base64"},
			 {"media_type", "image/png"}, {"data", std::string(90000, 'A')}}}},
		})}},
	});
	json out = ShrinkForSummary(h, 1 << 20);
	CHECK(out[0]["content"][1]["type"] == "text");
	CHECK(out[0]["content"][1]["text"] == "[image omitted]");
}

TEST_CASE("shrink: over budget drops oldest turns at a clean boundary") {
	json h = json::array();
	for (int i = 0; i < 40; ++i) {
		h.push_back(userMsg("question " + std::to_string(i)));
		for (const auto& m : thinkingToolTurn("t" + std::to_string(i),
		                                      1500, 1500))
			h.push_back(m);
		h.push_back(asstMsg("answer " + std::to_string(i)));
	}
	const size_t budget = 20000;
	json out = ShrinkForSummary(h, budget);
	CHECK(bytes(out) <= budget);
	REQUIRE(!out.empty());
	CHECK(out[0]["role"] == "user");
	CHECK(out[0]["content"].is_string());            // not a tool_result
	CHECK(out.back()["content"] == "answer 39");     // newest kept
	// every tool_result has its tool_use in the previous message
	for (size_t i = 0; i < out.size(); ++i) {
		const json& c = out[i]["content"];
		if (!c.is_array() || c.empty() || c[0].value("type", "") != "tool_result")
			continue;
		REQUIRE(i > 0);
		CHECK(out[i - 1]["content"][0]["id"] == c[0]["tool_use_id"]);
	}
}

TEST_CASE("shrink: a leading compaction summary pair survives the cut") {
	json h = json::array({
		userMsg("[previous conversation context follows]"),
		asstMsg("earlier summary"),
	});
	for (int i = 0; i < 40; ++i) {
		h.push_back(userMsg("q" + std::string(1000, 'x')));
		h.push_back(asstMsg("a" + std::string(1000, 'y')));
	}
	json out = ShrinkForSummary(h, 10000);
	CHECK(bytes(out) <= 10000);
	CHECK(out[0]["content"] == "[previous conversation context follows]");
	CHECK(out[1]["content"] == "earlier summary");
	CHECK(out[2]["role"] == "user");
	CHECK(out.size() < h.size());
}

TEST_CASE("shrink: a budget too small for anything keeps the newest turn") {
	json h = json::array({userMsg(std::string(5000, 'a')), asstMsg("b"),
	                      userMsg(std::string(5000, 'c')), asstMsg("d")});
	json out = ShrinkForSummary(h, 10);
	REQUIRE(out.size() == 2);
	CHECK(out[1]["content"] == "d");
}
