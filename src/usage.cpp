#include "usage.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

#include "api.h"

namespace usage {

namespace {

// The unified subscription windows, in display order: narrowest first,
// so the one most likely to bite is read first. The key fragment is
// spliced into `anthropic-ratelimit-unified-<key>-utilization` and
// `...-reset`.
struct WindowSpec {
	const char* key;
	const char* label;
};

const WindowSpec kWindowSpecs[] = {
	{ "5h",        "Current session"           },
	{ "7d",        "Current week (all models)" },
	{ "7d_sonnet", "Current week (Sonnet only)" },
};

constexpr const char* kUnifiedPrefix = "anthropic-ratelimit-unified-";
constexpr const char* kClassicPrefix = "anthropic-ratelimit-";

} // namespace

int Window::Percent() const
{
	// Round rather than truncate: a window at 0.999 is 100% used for
	// every practical purpose, and showing 99% there reads as headroom
	// that is not here.
	return static_cast<int>(utilization * 100.0 + 0.5);
}

const Window* Snapshot::Binding() const
{
	const Window* worst = nullptr;
	for (const Window& w : windows) {
		if (!w.valid)
			continue;
		if (worst == nullptr || w.utilization > worst->utilization)
			worst = &w;
	}
	return worst;
}

Snapshot Current()
{
	// One copy of the cache, taken once: it is written by whichever
	// threads are streaming and re-reading it per key could observe two
	// different instants in a single snapshot.
	const std::map<std::string, std::string> headers = api::LastRateHeaders();

	Snapshot snap;

	auto value = [&headers](const std::string& key) -> std::string {
		const auto it = headers.find(key);
		return it == headers.end() ? std::string() : it->second;
	};

	for (const WindowSpec& spec : kWindowSpecs) {
		const std::string base = std::string(kUnifiedPrefix) + spec.key;
		const std::string util = value(base + "-utilization");
		if (util.empty())
			continue;

		Window w;
		w.label = spec.label;
		w.valid = true;
		// Clamp: the header is a fraction, and a bar past its end is a
		// rendering bug rather than a reading.
		w.utilization = std::max(0.0, std::min(1.0, std::atof(util.c_str())));

		const std::string reset = value(base + "-reset");
		if (!reset.empty()) {
			const long long epoch = std::atoll(reset.c_str());
			if (epoch > 0)
				w.resetAt = static_cast<std::time_t>(epoch);
		}

		snap.windows.push_back(w);
	}

	snap.hasData = !snap.windows.empty();
	snap.representativeClaim = value(std::string(kUnifiedPrefix)
		+ "representative-claim");

	// No unified window, but some rate-limit header present, means this
	// account authenticates with an API key: it gets the classic
	// per-minute request/token limits instead of subscription windows.
	// Worth telling apart from "no request yet" — the first is a
	// permanent property of the credential, the second fixes itself.
	if (!snap.hasData) {
		const std::string prefix(kClassicPrefix);
		for (const auto& [name, unused] : headers) {
			(void)unused;
			if (name.compare(0, prefix.size(), prefix) == 0) {
				snap.hasClassicOnly = true;
				break;
			}
		}
	}

	return snap;
}

std::string FormatReset(std::time_t ts)
{
	if (ts == 0)
		return std::string();
	std::tm tm {};
	localtime_r(&ts, &tm);
	char out[64];
	std::strftime(out, sizeof(out), "%a %b %d at %H:%M (%Z)", &tm);
	return std::string(out);
}

std::string FormatRemaining(std::time_t ts)
{
	if (ts == 0)
		return std::string();
	const std::time_t now = std::time(nullptr);
	if (ts <= now)
		return std::string();

	long long secs = static_cast<long long>(ts - now);
	const long long days  = secs / 86400; secs %= 86400;
	const long long hours = secs / 3600;  secs %= 3600;
	const long long mins  = secs / 60;

	char out[32];
	if (days > 0)
		std::snprintf(out, sizeof(out), "%lldd %lldh", days, hours);
	else if (hours > 0)
		std::snprintf(out, sizeof(out), "%lldh %lldm", hours, mins);
	else
		std::snprintf(out, sizeof(out), "%lldm", mins);
	return std::string(out);
}

} // namespace usage
