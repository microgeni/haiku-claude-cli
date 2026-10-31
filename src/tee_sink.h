#ifndef HAIKU_CLAUDE_CLI_TEE_SINK_H
#define HAIKU_CLAUDE_CLI_TEE_SINK_H

#include "output_sink.h"

// TeeSink — an OutputSink that fans every event out to two underlying
// sinks. Used by the GUI to stream a locally-typed turn to both the
// chat window (fPrimary, a GuiSink) and the phone (fSecondary, a
// TelegramSink) while remote control is active, and by the CLI to do
// the same with a TerminalSink as primary.
//
// Both sinks must outlive the TeeSink. The TeeSink does not own them.
//
// Permission prompts go to the primary sink ONLY: whoever is typing
// owns the decision, and the primary is by definition the surface the
// turn was typed at. Routing AskPermission to both would pop a Telegram
// inline keyboard for a turn the local user is already answering, and
// the two replies would race. The secondary sink still sees the tool
// start/finish notices so the phone transcript stays coherent.
class TeeSink : public OutputSink {
public:
	// `primary` owns user interaction (permission prompts); `secondary`
	// is a passive mirror. Neither pointer is owned by the TeeSink.
	TeeSink(OutputSink* primary, OutputSink* secondary)
		: fPrimary(primary), fSecondary(secondary) {}

	~TeeSink() override = default;

	TeeSink(const TeeSink&)            = delete;
	TeeSink& operator=(const TeeSink&) = delete;

	void OnText(const std::string& chunk) override {
		if (fPrimary)   fPrimary->OnText(chunk);
		if (fSecondary) fSecondary->OnText(chunk);
	}

	// The remaining overrides exist because OutputSink gives several
	// events a default implementation that forwards to OnMeta(). Without
	// an explicit override here, TeeSink inherits that default, and the
	// forwarding happens at the TEE level: each child's own override is
	// bypassed and both children receive a flattened meta line instead.
	// The GUI lost extended thinking entirely this way and showed legacy
	// "[tool: X]" text in place of structured rows. Forward each event as
	// itself so every child renders it its own way.
	void OnThinking(const std::string& chunk) override {
		if (fPrimary)   fPrimary->OnThinking(chunk);
		if (fSecondary) fSecondary->OnThinking(chunk);
	}

	void OnNotice(const std::string& text) override {
		if (fPrimary)   fPrimary->OnNotice(text);
		if (fSecondary) fSecondary->OnNotice(text);
	}

	void OnToolBegin(const std::string& name,
	                 const std::string& detail) override {
		if (fPrimary)   fPrimary->OnToolBegin(name, detail);
		if (fSecondary) fSecondary->OnToolBegin(name, detail);
	}

	void OnToolRow(const ToolRow& row) override {
		if (fPrimary)   fPrimary->OnToolRow(row);
		if (fSecondary) fSecondary->OnToolRow(row);
	}

	void OnMeta(const std::string& text) override {
		if (fPrimary)   fPrimary->OnMeta(text);
		if (fSecondary) fSecondary->OnMeta(text);
	}

	void OnDiag(const std::string& text) override {
		if (fPrimary)   fPrimary->OnDiag(text);
		if (fSecondary) fSecondary->OnDiag(text);
	}

	void OnError(const std::string& text) override {
		if (fPrimary)   fPrimary->OnError(text);
		if (fSecondary) fSecondary->OnError(text);
	}

	void OnToolStatus(const std::string& phase) override {
		if (fPrimary)   fPrimary->OnToolStatus(phase);
		if (fSecondary) fSecondary->OnToolStatus(phase);
	}

	// Permission is a single-owner decision: route it to the primary
	// sink only. The secondary never blocks waiting for an answer.
	api::Permission AskPermission(const std::string& tool_name,
	                              const nlohmann::json& input,
	                              std::string* denial_reason) override {
		if (fPrimary)
			return fPrimary->AskPermission(tool_name, input, denial_reason);
		if (fSecondary)
			return fSecondary->AskPermission(tool_name, input, denial_reason);
		return api::Permission::Deny;
	}

	// Answer for whichever child reaches a terminal, so api.cpp can
	// still find the spinner and Flush() through the wrapper. Checks
	// both children because either position may hold the TerminalSink:
	// the GUI tees GuiSink with TelegramSink (neither is a terminal),
	// while the CLI tees TerminalSink with TelegramSink.
	TerminalSink* AsTerminalSink() override {
		if (fPrimary) {
			if (TerminalSink* const ts = fPrimary->AsTerminalSink())
				return ts;
		}
		if (fSecondary)
			return fSecondary->AsTerminalSink();
		return nullptr;
	}

private:
	OutputSink* fPrimary;
	OutputSink* fSecondary;
};

#endif // HAIKU_CLAUDE_CLI_TEE_SINK_H
