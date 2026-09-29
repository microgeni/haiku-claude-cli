// Bench list parsing and probe classification (bench.h). The outputs are
// real ones, captured from taurus / rpi500p / mini on 2026-09-29.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>

#include "bench.h"

using bench::State;

namespace {
const bench::Bench kTaurus { "taurus", "user@taurus.microgeni.synology.me", "" };
const bench::Bench kRpi { "rpi500p", "rpi500p", "bash -lc \"bench-claim query\"" };
const bench::Bench kMini { "mini", "mini", "true" };

const std::string kHeldByMaja =
	"\nWelcome to the Haiku shell.\n\n"
	"HELD  rpi500p  holder=Maja Ros\xC3\xA9n card=T139 pid=none "
	"taken=2026-09-29 07:59:18 renewed=never renews=0 ttl=1800s left=1694s "
	"from=172.21.11.199 note=\"restore pending settings-guard snapshot\"\n"
	"      left= is authoritative (renewed+ttl-now); it changes if the holder renews\n";
}  // namespace


TEST_CASE("the file: comments, blanks, trimming, and a probe containing '|'")
{
	const auto b = bench::Parse(
		"# name | target | probe\n\n"
		" taurus | user@taurus.microgeni.synology.me |\n"
		"rpi500p|rpi500p| bash -lc \"bench-claim query | head -1\"\n"
		"nameonly\n"
		"| no-name |\n");
	REQUIRE(b.size() == 2);
	CHECK(b[0].name == "taurus");
	CHECK(b[0].target == "user@taurus.microgeni.synology.me");
	CHECK(b[0].probe.empty());
	CHECK(b[1].probe == "bash -lc \"bench-claim query | head -1\"");
	CHECK(bench::Path("/p/") == "/p/.claude/benches");
	CHECK(bench::Path("").empty());
}

TEST_CASE("FREE is idle")
{
	const auto s = bench::Classify(kTaurus, 0, false,
		"FREE  taurus  (2026-09-29 08:01:12)\n", "");
	CHECK(s.state == State::Idle);
	CHECK(s.detail.rfind("FREE", 0) == 0);
}

TEST_CASE("HELD by someone else: holder with a space, card, time left; shell noise skipped")
{
	const auto s = bench::Classify(kRpi, 1, false, kHeldByMaja, "Daniel");
	CHECK(s.state == State::InUse);
	CHECK(s.summary == "Maja Ros\xC3\xA9n \xC2\xB7 T139 \xC2\xB7 28 min left");
}

TEST_CASE("HELD by BENCH_HOLDER is yours, whatever the remote exit code says")
{
	CHECK(bench::Classify(kRpi, 1, false, kHeldByMaja, "maja ros\xC3\xA9n").state
	      == State::Yours);
	const std::string you =
		"HELD  taurus  holder=Moa (you) card=T5 pid=none left=100s\n";
	CHECK(bench::Classify(kTaurus, 2, false, you, "Moa").state == State::Yours);
	// ssh does not carry our environment, so the remote "(you)" alone is
	// not proof: without a local BENCH_HOLDER nobody is "you".
	CHECK(bench::Classify(kTaurus, 2, false, you, "").state == State::InUse);
}

TEST_CASE("stale and clock anomaly")
{
	CHECK(bench::Classify(kTaurus, 3, false,
		"STALE (ttl expired 12s ago)  taurus  holder=Vera card=T9 left=-12s\n", "")
		.state == State::Stale);
	const auto c = bench::Classify(kRpi, 4, false,
		"HELD? clock anomaly: now 1970-01-01 < last renew  rpi500p  holder=Vera card=T9\n", "");
	CHECK(c.state == State::Clock);
}

TEST_CASE("unreachable and timed out are offline")
{
	const auto s = bench::Classify(kTaurus, 255, false,
		"ssh: connect to host taurus port 22: No route to host\n", "");
	CHECK(s.state == State::Offline);
	CHECK(s.detail.find("No route to host") != std::string::npos);
	CHECK(bench::Classify(kTaurus, 0, true, "", "").state == State::Offline);
}

TEST_CASE("reachable without a reservation answer is online")
{
	// mini: a plain reachability probe.
	const auto m = bench::Classify(kMini, 0, false, "", "");
	CHECK(m.state == State::Online);
	CHECK(m.summary.empty());
	// bench-claim missing on the host.
	const auto n = bench::Classify(kTaurus, 127, false,
		"bash: bench-claim: command not found\n", "");
	CHECK(n.state == State::Online);
	CHECK(n.summary == "no bench-claim");
}

TEST_CASE("time left reads naturally")
{
	auto held = [](const std::string& left) {
		return bench::Classify(kTaurus, 1, false,
			"HELD  taurus  holder=A card=T1 left=" + left + "\n", "").summary;
	};
	CHECK(held("45s") == "A \xC2\xB7 T1 \xC2\xB7 45 s left");
	CHECK(held("2700s") == "A \xC2\xB7 T1 \xC2\xB7 45 min left");
	CHECK(held("10800s") == "A \xC2\xB7 T1 \xC2\xB7 3 h left");
}
