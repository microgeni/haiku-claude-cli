#ifndef HAIKU_CLAUDE_CLI_USAGE_H
#define HAIKU_CLAUDE_CLI_USAGE_H

#include <ctime>
#include <string>
#include <vector>

// Account usage against Anthropic's published rate limits.
//
// This is the ACCOUNT's usage as Anthropic reports it, not our own
// token accounting — that is stats.h, which counts what we sent and
// estimates what it cost. The two answer different questions and are
// deliberately separate modules: stats.h knows our history and nothing
// about limits; this knows the limits and nothing about history.
//
// The source is the `anthropic-ratelimit-unified-*` response headers
// cached by api::LastRateHeaders(). Nothing here makes a request, so a
// caller can poll it as often as it likes for free. The corollary is
// that there is NO DATA until the process has made a request: a freshly
// launched app has an empty cache, and Snapshot().hasData is false
// until the first turn completes. Callers must render that state rather
// than drawing an authoritative-looking 0%.
//
// Consumed by the CLI's /usage command and the GUI's Usage view, which
// is why the parsing lives here instead of in either one.
namespace usage {

// One rate-limit window (a 5-hour session, a 7-day week, ...).
struct Window {
	// Human-readable name for display, e.g. "Current week (Sonnet only)".
	std::string label;
	// Fraction of the window consumed, 0.0–1.0 as the header reports it.
	// Clamped on parse: a limit cannot be more than fully used, and a
	// bar drawn past its end is a rendering bug, not a reading.
	double utilization = 0.0;
	// When the window rolls over. 0 when the header was absent or
	// unparseable — display must then omit the reset line rather than
	// print the epoch.
	std::time_t resetAt = 0;
	// True when this window's utilization header was present. A window
	// that Anthropic did not report is omitted from Snapshot::windows
	// entirely, so this is a belt-and-braces guard for direct users.
	bool valid = false;

	// Utilization as a whole percentage, for display.
	int Percent() const;
};

// The complete picture at one instant.
struct Snapshot {
	// False when the header cache held no unified rate-limit data —
	// either no request has been made yet, or this account authenticates
	// with an API key, which returns the classic per-minute headers
	// instead of the unified subscription windows.
	bool hasData = false;

	// True when the cache held SOME anthropic-ratelimit-* header but no
	// unified window. Distinguishes "API key, wrong header family" from
	// "no request made yet", so the UI can say which.
	bool hasClassicOnly = false;

	// Reported windows, in display order, narrowest first. Only windows
	// Anthropic actually reported appear here.
	std::vector<Window> windows;

	// Which window Anthropic considers binding right now, verbatim from
	// `-representative-claim`. Empty when not reported.
	std::string representativeClaim;

	// The window closest to exhausted, or nullptr when there are none.
	// This is the one a status indicator should reflect: it is the one
	// that will actually stop you.
	const Window* Binding() const;
};

// Read and parse the current header cache. Cheap and side-effect free.
Snapshot Current();

// Format a reset time for display in the local timezone, e.g.
// "Thu Oct 09 at 18:00 (CEST)". Returns an empty string for ts == 0.
std::string FormatReset(std::time_t ts);

// Format the time remaining until `ts` compactly, e.g. "4h 12m" or
// "2d 3h". Returns an empty string for ts == 0 or a time in the past.
// Useful where a full timestamp does not fit, such as a tooltip or a
// status row.
std::string FormatRemaining(std::time_t ts);

} // namespace usage

#endif // HAIKU_CLAUDE_CLI_USAGE_H
