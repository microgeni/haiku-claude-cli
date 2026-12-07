#include "skill_review.h"

#include <atomic>

namespace skill_review {

namespace {

// Default matches the Hermes agent's `skills.creation_nudge_interval`.
// Ten rounds is roughly "this turn involved real investigation": below
// it, turns are overwhelmingly lookups and one-line edits with no
// transferable route in them.
std::atomic<int> g_interval { 10 };

} // namespace

int Interval()
{
	return g_interval.load();
}

void SetInterval(int rounds)
{
	g_interval.store(rounds < 0 ? 0 : rounds);
}

bool ShouldReview(int toolRounds)
{
	const int interval = g_interval.load();
	return interval > 0 && toolRounds >= interval;
}

std::string BuildPrompt()
{
	// Written as one instruction rather than assembled from fragments:
	// it is read far more often by people than by the model, and the
	// ordering — what to do, then what NOT to do — is the whole point.
	return
		"The task above is finished and your reply has already been sent. "
		"Nobody is waiting for you now. Review the conversation and decide "
		"what, if anything, the skill library should learn from it.\n"
		"\n"
		"Be willing to act. Most substantial sessions leave something "
		"behind, and a pass that records nothing from a session that taught "
		"you something is a loss, not a safe default. But recording the "
		"wrong thing is worse than recording nothing, so read the "
		"exclusions below before you write.\n"
		"\n"
		"## What counts as worth keeping\n"
		"\n"
		"Any ONE of these is enough:\n"
		"- A non-obvious technique, fix, or debugging route emerged — "
		"especially one that took several wrong turns to find. The value is "
		"the route, not the destination.\n"
		"- A skill you loaded this session turned out to be wrong, "
		"incomplete or stale. Correct it now, while you know what was "
		"missing.\n"
		"- The user corrected how you worked — your approach, format, or "
		"assumptions. Being told \"don't do it that way\" is a first-class "
		"signal: fold it into the procedure that governs this kind of task "
		"so the next session starts out right.\n"
		"\n"
		"## Where it goes — take the earliest that fits\n"
		"\n"
		"1. **Correct a skill you actually loaded this session.** It was in "
		"play and it was wrong or thin; it is the right home for the "
		"lesson, whoever wrote it.\n"
		"2. **Extend an existing skill** that already covers this class of "
		"work. Use the `Skill` tool to read it first, then write it back "
		"whole with your addition folded in.\n"
		"3. **Create a new skill** only when nothing covers this class of "
		"work. Name it for the CLASS of task, never for today's instance: "
		"not an error string, not a ticket number, not a one-off codename. "
		"If the name only makes sense for the problem you just solved, you "
		"want option 1 or 2 instead.\n"
		"\n"
		"A library of forty near-duplicate procedures is one nobody can "
		"route through — each new skill makes every other skill slightly "
		"harder to find, so creating one is a real cost and not a free "
		"action.\n"
		"\n"
		"## What NOT to record\n"
		"\n"
		"These become permanent, self-imposed constraints that bite long "
		"after the cause is gone:\n"
		"\n"
		"- **Environment-specific breakage.** A missing package, an "
		"unconfigured credential, a path wrong only on this machine, a "
		"\"command not found\". The user can fix those; they are not "
		"durable rules.\n"
		"- **That a tool or feature \"does not work\".** This is the worst "
		"one. It hardens into a refusal you will cite against yourself for "
		"months after the thing is fixed. If a tool failed because of "
		"setup, record the SETUP STEP that fixes it — never the verdict.\n"
		"- **Transient failures that resolved on retry.** If retrying "
		"worked, the lesson is the retry, not the original error.\n"
		"- **One-off requests.** A single summary, a single review, a "
		"question answered. No recurring shape, no skill.\n"
		"- **Anything you did not get working.** If the session ended "
		"without a method that demonstrably worked, do NOT write the "
		"attempts up as a procedure. That presents untested guesses as "
		"validated guidance, and a future session will trust it and repeat "
		"your dead ends. Either record nothing, or record only the one part "
		"you actually confirmed.\n"
		"\n"
		"Write only a procedure you ran to completion in this conversation. "
		"A skill describing what ought to work is worse than no skill, "
		"because it will be followed.\n"
		"\n"
		"## How to write it\n"
		"\n"
		"Use the `WriteSkill` tool. Writing an existing skill replaces it, "
		"so pass the whole corrected procedure, not just the delta.\n"
		"\n"
		"- `description`: one line, 60 characters or fewer, saying WHEN to "
		"reach for this. It is a trigger, not a summary, and it is loaded "
		"into every future session — so this limit is enforced.\n"
		"- `body`: open with a \"When to use\" section giving the trigger "
		"conditions, then the steps in order with the real commands, what "
		"each one proves, and what failure looks like. Imperative rules, "
		"not a narrative of what you did. Drop ticket numbers and dates: "
		"the rule has to stand without the story.\n"
		"\n"
		"## Your reply\n"
		"\n"
		"You are talking to a log, not a person. State in one or two lines "
		"what you wrote and why, or say \"Nothing to save.\" and stop — "
		"which is a legitimate outcome when the session genuinely taught "
		"you nothing transferable, just not the default one.";
}

} // namespace skill_review
