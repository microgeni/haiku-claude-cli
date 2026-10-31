#include "compaction_pass.h"

#include <thread>
#include <utility>

#include "api.h"
#include "output_sink.h"

namespace compaction_pass {

using json = nlohmann::json;

namespace {

// The background pass asks for the summary only.
//
// The synchronous /compact prompt also asks the model to persist
// claude:summary attributes with WriteAttr, which needs the tool loop. A
// background pass cannot use api::SendWithTools: it flushes the terminal and
// installs the process-wide Esc guard, which is documented as fatal from a
// worker thread in the CLI — the same reason subagent.cpp runs its own tool
// loop rather than calling it. So the pass runs tools-free, and a compaction
// served from a prepared summary skips the attribute-writing step rather
// than doing it unsafely. The synchronous path is unchanged and still does
// both, so what this costs is an opportunistic write at some compactions,
// not the feature.
constexpr const char* kPrepareSummaryPrompt =
	"Summarize the preceding conversation in 2-3 short paragraphs, "
	"preserving important context, decisions, code, and open questions. "
	"Reply with only the summary.";

// Swallows everything a background turn would otherwise print. Without it,
// SendConversation builds a TerminalSink and the pass would write over the
// user's prompt from another thread.
struct QuietSink : OutputSink {
	void OnText(const std::string&)       override {}
	void OnMeta(const std::string&)       override {}
	void OnDiag(const std::string&)       override {}
	void OnError(const std::string&)      override {}
	void OnToolStatus(const std::string&) override {}
	api::Permission AskPermission(const std::string&, const json&,
	                              std::string*) override {
		// A tools-free pass cannot reach this; deny rather than block a
		// detached thread on a prompt nobody will see.
		return api::Permission::Deny;
	}
};

} // namespace

std::shared_ptr<State> MakeState()
{
	return std::make_shared<State>();
}

void Start(const std::shared_ptr<State>& state, const json& messages,
           const config::Auth& auth, const std::string& model, int maxTokens,
           std::string composedSystem)
{
	if (!state) return;
	if (!messages.is_array() || messages.empty()) return;

	{
		std::lock_guard<std::mutex> lk(state->mu);
		if (state->prepared.ready) {
			if (prepared_compaction::IsValid(state->prepared, messages)) return;
			state->prepared = prepared_compaction::Prepared{};
		}
	}
	if (state->running.exchange(true)) return; // one pass at a time

	prepared_compaction::Prepared pending;
	pending.prefixLen   = messages.size();
	pending.fingerprint = prepared_compaction::Fingerprint(messages,
		pending.prefixLen);

	// Snapshot: `messages` keeps growing while the pass runs, and the summary
	// must describe exactly the prefix the fingerprint covers.
	json request = messages;
	request.push_back({{"role", "user"}, {"content", kPrepareSummaryPrompt}});

	std::thread([state, pending, request = std::move(request), auth, model,
	             maxTokens, composedSystem = std::move(composedSystem)]() mutable {
		QuietSink sink;
		const auto r = api::SendConversation(auth, model, maxTokens, request,
			composedSystem, /*include_tools=*/false, &sink);
		if (r.exit_code == 0 && !r.assistant_text.empty()) {
			pending.summary = r.assistant_text;
			pending.ready   = true;
			{
				std::lock_guard<std::mutex> lk(state->mu);
				state->prepared = pending;
			}
			config::LogLine("prepared compaction ready: "
				+ std::to_string(pending.prefixLen) + " messages, "
				+ std::to_string(r.input_tokens) + " in / "
				+ std::to_string(r.output_tokens) + " out");
		} else {
			// Nothing to report to the user: the turn is over and they have
			// moved on. The synchronous path covers the threshold if it is
			// reached, so a failed pass costs latency, never correctness.
			config::LogLine("prepared compaction failed (exit "
				+ std::to_string(r.exit_code) + ")");
		}
		state->running.store(false);
	}).detach();
}

bool TryApply(State& state, json& messages)
{
	std::lock_guard<std::mutex> lk(state.mu);
	if (!prepared_compaction::IsValid(state.prepared, messages)) return false;
	messages        = prepared_compaction::Splice(state.prepared, messages);
	state.prepared  = prepared_compaction::Prepared{};
	return true;
}

void Discard(State& state)
{
	std::lock_guard<std::mutex> lk(state.mu);
	state.prepared = prepared_compaction::Prepared{};
}

} // namespace compaction_pass
