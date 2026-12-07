#ifndef HAIKU_CLAUDE_CLI_SKILL_REVIEW_H
#define HAIKU_CLAUDE_CLI_SKILL_REVIEW_H

#include <string>

// Post-turn skill review — the learning loop's automatic half.
//
// ── Why a separate pass at all ──────────────────────────────────────
// Until now the only thing that created skills was an instruction in the
// system prompt ("write it up as a skill immediately"), executed inline
// by the model during the user's own turn. That has a structural flaw:
// it competes with the user's task for attention and context budget, so
// it is dropped exactly when a turn was long, tangled and interesting —
// i.e. on the turns most worth capturing. The instruction is cheapest to
// ignore precisely when it matters most.
//
// So the capture is ALSO run as its own pass, after the reply has been
// delivered. It sees the finished conversation, has nothing else to do,
// and cannot be crowded out. The inline instruction stays: between them,
// a skill gets written either during the turn or just after it.
//
// ── Why it runs after delivery, never before ────────────────────────
// The user is waiting for an answer, not for bookkeeping. The review is
// spawned once the turn's final text has already gone to the sink, on a
// detached thread, so it cannot add a single millisecond to the latency
// the user actually feels. Nothing joins it: if the process exits first,
// the review is abandoned, which costs a skill and nothing else.
//
// ── What it costs ───────────────────────────────────────────────────
// A real model turn over the whole transcript — the most expensive thing
// in this file. That is why it is rate-limited by tool rounds rather
// than run after every turn: a one-round "what does this flag do?"
// exchange has nothing to teach, and reviewing it would be pure waste.
namespace skill_review {

// Tool rounds a turn must have used before its transcript is worth
// reviewing, from the `skill_review_interval` config key (default 10).
// 0 disables the review entirely.
//
// The threshold counts ALL tool rounds, not just mutating ones: a turn
// that spent fifteen rounds reading and grepping its way to an
// understanding is exactly the kind whose route is worth recording, even
// though it changed nothing.
int Interval();

// Set the threshold from config. Called by config::ApplyToolPolicy, the
// one function both front-ends run with a parsed Config.
void SetInterval(int rounds);

// True when a turn that used `toolRounds` rounds should be reviewed.
//
// The count is per-turn, deliberately, rather than accumulated across
// turns since the last skill was written (which is what Hermes does).
// An accumulator would have to live somewhere, and the obvious places
// are both wrong: a process-wide one lets one GUI tab's work trigger a
// review of another's, and a thread-local one resets per turn in the GUI
// (fresh worker thread) while persisting in the CLI (one main thread) —
// so the same setting would mean different things in the two
// front-ends. Per-turn is the same everywhere and needs no state. The
// cost is that a long task split across several short turns may never
// trip the threshold; the inline instruction still covers that case.
bool ShouldReview(int toolRounds);

// The review instruction, appended to the finished transcript as a final
// user message.
//
// This is where the authoring standards live in full. They are
// deliberately NOT in the system prompt: SystemBlock() is in the cached
// prefix of every single request, so every sentence there is paid for by
// every turn forever, whereas this text is paid for only when a review
// actually runs. The system prompt therefore carries the short version
// and this carries the whole of it.
std::string BuildPrompt();

} // namespace skill_review

#endif // HAIKU_CLAUDE_CLI_SKILL_REVIEW_H
