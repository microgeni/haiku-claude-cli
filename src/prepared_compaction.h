#ifndef HAIKU_CLAUDE_CLI_PREPARED_COMPACTION_H
#define HAIKU_CLAUDE_CLI_PREPARED_COMPACTION_H

#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

// Policy and splice rules for *prepared* compaction: summarising the
// conversation in the background, before the auto-compact threshold is
// crossed, so that crossing it costs no model call.
//
// Why this exists. Auto-compact currently fires in session.cpp after a turn
// whose input tokens crossed the threshold, and runs a full summarisation
// round-trip — including the WriteAttr tool calls /compact asks for —
// before the user can send anything else. The reply is already on screen by
// then, so this is not a stalled answer, but it does block the next prompt
// for as long as a summarisation takes.
//
// A prepared pass hides that latency by doing the work earlier, while the
// user is reading or typing. It does NOT compact more often: the threshold
// is unchanged. Compacting *more* frequently would be actively harmful —
// every compaction rewrites the prompt prefix and invalidates the provider
// prompt cache, which is why the aggressive variants in the agent this was
// modelled on are off by default.
//
// The logic here is pure and dependency-free so the parts most likely to
// harbour an off-by-one — the band test and the splice boundary — can be
// unit tested without a network client or a thread.
namespace prepared_compaction {

// How far below the trigger the preparing band starts, as a fraction of the
// trigger. A pass begun inside this band has roughly one turn to finish
// before the threshold is crossed.
constexpr double kPrepareBandRatio = 0.12;

// True when `inputTokens` sits in the band below the trigger: close enough
// that a compaction is probably one or two turns away, but not yet over.
// Returns false at or above the trigger, where the synchronous path takes
// over and a prepared pass would be too late to help.
bool InPrepareBand(int inputTokens, int window, double triggerRatio,
                   double bandRatio = kPrepareBandRatio);

// A background summary together with the history prefix it describes.
//
// `prefixLen` is a count of messages, captured at a turn boundary. That it
// is a *turn* boundary is load-bearing: a boundary in the middle of a tool
// round would put an assistant tool_use in the summarised prefix and leave
// its matching user tool_result at the head of the verbatim tail, and the
// API rejects a tool_result with no preceding tool_use.
struct Prepared {
	std::size_t prefixLen = 0;
	std::string fingerprint;
	std::string summary;
	bool        ready = false;
};

// Cheap identity of messages[0, prefixLen). Used to notice that the history
// a summary describes is no longer the live prefix — most obviously because
// a manual /compact replaced the whole array in the meantime, which would
// otherwise splice a summary of a conversation that no longer exists.
std::string Fingerprint(const nlohmann::json& messages, std::size_t prefixLen);

// Whether `p` can still be spliced onto `messages`.
//
// Requires: a ready summary, a prefix that still exists and still matches
// its fingerprint, and a tail that begins with a user message. The last
// check is the guard against the orphan-tool_result hazard described above;
// it costs nothing and turns a malformed request into a fallback.
bool IsValid(const Prepared& p, const nlohmann::json& messages);

// The compacted history: the same marker-plus-summary pair /compact
// produces, followed verbatim by every message appended since the pass
// started.
//
// Carrying that tail is what makes a prepared summary safe to use at all.
// The summary describes the conversation as it stood when the pass began;
// splicing it alone would silently discard whichever turns happened while
// it ran. It also means a prepared compaction preserves recent context that
// the synchronous path, which summarises everything, does not.
nlohmann::json Splice(const Prepared& p, const nlohmann::json& messages);

} // namespace prepared_compaction

#endif // HAIKU_CLAUDE_CLI_PREPARED_COMPACTION_H
