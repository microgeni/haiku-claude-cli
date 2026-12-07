#ifndef HAIKU_CLAUDE_CLI_OUTPUT_SINK_H
#define HAIKU_CLAUDE_CLI_OUTPUT_SINK_H

#include <cstddef>
#include <string>
#include <nlohmann/json.hpp>

// Forward-declare api::Permission so OutputSink can reference it without
// pulling in api.h (which would create a circular dependency since api.h
// forward-declares OutputSink).
namespace api { enum class Permission { Allow, Deny }; }

// Forward-declared for AsTerminalSink() below. output_sink.h must not
// include terminal_sink.h, which includes this header.
class TerminalSink;

// OutputSink — the UI seam between the API/tool-use core and any
// front-end (terminal, GUI, Telegram). The core emits semantic events
// through this interface; each front-end implements it independently.
// The terminal front-end (TerminalSink) wraps the existing tui:: calls
// so the CLI behaves identically after the seam is introduced.
//
// All methods are called from the worker thread that runs SendWithTools.
// Implementations that touch UI widgets must marshal to the appropriate
// UI thread themselves.
struct OutputSink {
	virtual ~OutputSink() = default;

	// A chunk of streamed assistant text arrived (SSE text_delta).
	virtual void OnText(const std::string& chunk) = 0;

	// A chunk of streamed extended-thinking reasoning arrived (SSE
	// thinking_delta). Front-ends render this dim / de-emphasized, or
	// ignore it. Default is a no-op so sinks that don't care (Telegram)
	// need no change.
	virtual void OnThinking(const std::string& /*chunk*/) {}

	// A meta/status notice should be displayed (tool notices,
	// "[interrupted]", etc.).
	virtual void OnMeta(const std::string& text) = 0;

	// A user-facing advisory that is NOT routine tool chatter. Separate
	// from OnMeta() because the GUI suppresses meta entirely (it renders
	// tool activity structurally), which would silently swallow anything
	// sent that way. The default forwards to OnMeta(), so terminal and
	// Telegram front-ends keep their existing behaviour without change.
	//
	// NOTE: currently has no callers — the workflow-memory nudge was its
	// only user and has been removed. Kept as the general-purpose
	// advisory channel for whatever needs one next.
	virtual void OnNotice(const std::string& text) { OnMeta(text); }

	// A non-fatal diagnostic to stderr (retry notices, token-refresh
	// messages, etc.). Dim in the terminal; suppressed in Telegram.
	virtual void OnDiag(const std::string& text) = 0;

	// A hard error occurred (HTTP error, stream error, curl failure).
	// The terminal sink prints tui::ErrorLabel() + text to stderr.
	virtual void OnError(const std::string& text) = 0;

	// A tool is starting or finishing. Empty `phase` = done.
	virtual void OnToolStatus(const std::string& phase) = 0;

	// A tool is about to run. `detail` is the one-line argument summary.
	//
	// Like OnToolRow below, the default reproduces the legacy meta line
	// exactly. TerminalSink suppresses it under the modern layout,
	// where the completed row supersedes the announcement.
	virtual void OnToolBegin(const std::string& name,
	                         const std::string& detail) {
		OnMeta("[tool: " + name + " " + detail + "]");
	}

	// One completed tool call, as structured data rather than a
	// pre-formatted notice. `detail` is the one-line argument summary,
	// `seconds` the wall-clock duration, `note` an optional trailing
	// annotation ("exit 1").
	//
	// The default implementation reproduces the legacy
	// "[tool: X -> N bytes]" meta line byte for byte, so front-ends
	// that render tool activity structurally (GUI, Telegram) or just
	// echo meta (Telegram's log) are unaffected. Only TerminalSink
	// overrides it, to draw the glyph row.
	struct ToolRow {
		std::string name;
		std::string detail;
		double      seconds = 0.0;
		bool        ok      = true;
		std::size_t bytes   = 0;
		std::string note;
	};

	virtual void OnToolRow(const ToolRow& row) {
		OnMeta(row.ok
			? "[tool: " + row.name + " -> " + std::to_string(row.bytes) + " bytes]"
			: "[tool: " + row.name + " -> error]");
	}

	// Request permission to run a destructive tool. Blocks until the
	// user responds. Returns Allow or Deny. `denial_reason` may be null.
	virtual api::Permission AskPermission(const std::string& tool_name,
	                                      const nlohmann::json& input,
	                                      std::string* denial_reason) = 0;

	// The TerminalSink this sink ultimately writes to, or null if it
	// does not reach a terminal at all.
	//
	// api.cpp needs the concrete TerminalSink for two things the
	// OutputSink interface deliberately does not express: wiring the
	// live input-token counter into the spinner, and Flush()ing a
	// trailing partial line when the transfer ends. It used to find it
	// with dynamic_cast<TerminalSink*>(&sink), which a wrapper defeats —
	// a TeeSink holding a TerminalSink is not itself one, so teeing a
	// local turn to the phone silently lost the spinner teardown and the
	// last line of the reply.
	//
	// Asking the sink to identify its terminal lets a wrapper answer for
	// what it wraps. Only override this to return a TerminalSink that
	// really is downstream of this sink.
	virtual TerminalSink* AsTerminalSink() { return nullptr; }
};

#endif // HAIKU_CLAUDE_CLI_OUTPUT_SINK_H
