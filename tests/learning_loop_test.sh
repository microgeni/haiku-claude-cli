#!/usr/bin/env bash
# Learning-loop tests — verify the features ported from the Hermes
# agent study:
#
#   LL1-LL4  skill usage telemetry + lifecycle via BFS attributes
#   LL5-LL7  /learn prompt construction
#   LL8-LL9  tiered system prompt (cache-friendly stable prefix)
#   LL10-LL11 large tool output spilled to disk, not truncated away
#   LL12     iteration budget constants wired into the tool loop
#
# Run from the project root after a successful build:
#
#   bash tests/learning_loop_test.sh
#
# The BFS-attribute tests only assert real behaviour on Haiku; on
# other platforms the usage API is a documented no-op and those
# checks are skipped.

set -euo pipefail

PASS=0
FAIL=0
SKIP=0

step()  { echo; echo "--- $* ---"; }
pass()  { echo "PASS"; PASS=$((PASS+1)); }
fail()  { echo "FAIL: $*" >&2; FAIL=$((FAIL+1)); }
skip()  { echo "SKIP: $*"; SKIP=$((SKIP+1)); }

JSON_CFLAGS=$(pkg-config --cflags nlohmann_json 2>/dev/null || true)

OBJ_SKILLS="build/skills.o"
OBJ_PATHS="build/paths.o"
OBJ_LEARN="build/learn.o"
for o in "$OBJ_SKILLS" "$OBJ_PATHS" "$OBJ_LEARN"; do
	[ -f "$o" ] || { echo "FAIL: missing $o — run 'make' first" >&2; exit 1; }
done

IS_HAIKU=0
[ "$(uname -s)" = "Haiku" ] && IS_HAIKU=1

WORK=$(mktemp -d /tmp/claude-learn-test.XXXXXX)
trap 'rm -rf "$WORK"' EXIT

# ── Fixtures ────────────────────────────────────────────────────────
mkdir -p "$WORK/skills/fresh-skill"
cat > "$WORK/skills/fresh-skill/SKILL.md" <<'EOF'
---
name: fresh-skill
description: Do a fresh thing.
---
# Fresh Skill
Body.
EOF

mkdir -p "$WORK/skills/old-skill"
cat > "$WORK/skills/old-skill/SKILL.md" <<'EOF'
---
name: old-skill
description: Do an old thing.
---
# Old Skill
Body.
EOF

mkdir -p "$WORK/proj/.claude/skills"

# Age old-skill's SKILL.md well past the archive threshold so the
# never-used path ages from mtime.
touch -t 202001010000 "$WORK/skills/old-skill/SKILL.md"

# ── Driver ──────────────────────────────────────────────────────────
cat > "$WORK/driver.cpp" <<'EOF'
#include <iostream>
#include <string>
#include "skills.h"
#include "learn.h"

int main(int argc, char** argv) {
	const std::string base = argc > 1 ? argv[1] : ".";
	skills::Load(base + "/skills", base + "/proj/.claude/skills");

	// Baseline: both skills present, no uses recorded yet.
	const auto fresh = skills::Find("fresh-skill");
	std::cout << "FRESH_USES0=" << (fresh ? fresh->uses : -1) << "\n";

	// Record two uses of fresh-skill.
	bool found = false;
	skills::Expand("fresh-skill", "", found);
	skills::RecordUse("fresh-skill");
	skills::Load(base + "/skills", base + "/proj/.claude/skills");
	const auto fresh2 = skills::Find("fresh-skill");
	std::cout << "FRESH_USES2=" << (fresh2 ? fresh2->uses : -1) << "\n";
	std::cout << "FRESH_LASTUSED_SET=" << (fresh2 && fresh2->lastUsed > 0) << "\n";

	// Lifecycle: old-skill (mtime in 2020, never used) must archive;
	// fresh-skill (just used) must stay active. An unset state attribute
	// means active — a no-op sweep deliberately writes nothing — so
	// normalise it here to keep the assertion about behaviour, not
	// about whether an attribute happens to exist.
	// Garbage mark disabled (0) so this exercises stale/archived only;
	// the garbage transition is asserted by LL4b below.
	skills::ApplyLifecycle(30, 90, 0);
	const auto oldS = skills::Find("old-skill");
	const auto freshS = skills::Find("fresh-skill");
	auto norm = [](const std::string& s) {
		return s.empty() ? std::string("active") : s;
	};
	std::cout << "OLD_STATE=" << (oldS ? norm(oldS->state) : "MISSING") << "\n";
	{
		// Same skills, now with the garbage threshold live.
		skills::ApplyLifecycle(30, 90, 180);
		const auto oldG = skills::Find("old-skill");
		const auto freshG = skills::Find("fresh-skill");
		std::cout << "OLD_STATE_GC="   << (oldG ? norm(oldG->state) : "MISSING") << "\n";
		std::cout << "FRESH_STATE_GC=" << (freshG ? norm(freshG->state) : "MISSING") << "\n";
	}
	std::cout << "FRESH_STATE=" << (freshS ? norm(freshS->state) : "MISSING") << "\n";

	// Archived skills must not appear in the system prompt.
	const std::string sys = skills::SystemBlock();
	std::cout << "SYS_OMITS_ARCHIVED=" << (sys.find("old-skill") == std::string::npos) << "\n";
	std::cout << "SYS_HAS_FRESH=" << (sys.find("fresh-skill") != std::string::npos) << "\n";

	// Pinning revives an archived skill and exempts it.
	skills::SetPinned("old-skill", true);
	skills::ApplyLifecycle(30, 90);
	const auto pinned = skills::Find("old-skill");
	std::cout << "PINNED_FLAG=" << (pinned && pinned->pinned) << "\n";
	std::cout << "PINNED_STATE=" << (pinned ? pinned->state : "MISSING") << "\n";

	// /learn prompt construction.
	const std::string p1 = learn::BuildPrompt("https://example.com/api focus on auth");
	std::cout << "LEARN_HAS_REQ=" << (p1.find("focus on auth") != std::string::npos) << "\n";
	std::cout << "LEARN_HAS_60=" << (p1.find("60 characters") != std::string::npos) << "\n";
	std::cout << "LEARN_HAS_TOOLS=" << (p1.find("`WebFetch`") != std::string::npos) << "\n";
	const std::string p2 = learn::BuildPrompt("   ");
	std::cout << "LEARN_EMPTY_FALLBACK="
		<< (p2.find("this conversation") != std::string::npos) << "\n";
	return 0;
}
EOF

step "compile learning-loop test driver"
BE_LIB=""
[ "$IS_HAIKU" = "1" ] && BE_LIB="-lbe"
g++ -std=c++17 -Isrc $JSON_CFLAGS "$WORK/driver.cpp" \
	"$OBJ_SKILLS" "$OBJ_PATHS" "$OBJ_LEARN" $BE_LIB -o "$WORK/driver" \
	|| { fail "driver failed to compile"; echo "Results: $PASS passed, $((FAIL+1)) failed"; exit 1; }
pass

REPORT=$("$WORK/driver" "$WORK")
get() { echo "$REPORT" | grep "^$1=" | cut -d= -f2-; }

# ── LL1-LL4: usage telemetry + lifecycle ────────────────────────────
step "LL1: fresh skill starts with zero recorded uses"
[ "$(get FRESH_USES0)" = "0" ] && pass || fail "expected 0 (got $(get FRESH_USES0))"

if [ "$IS_HAIKU" = "1" ]; then
	step "LL2: Expand + RecordUse bump the use counter, persisted to BFS"
	[ "$(get FRESH_USES2)" = "2" ] && pass \
		|| fail "expected 2 uses after Expand+RecordUse (got $(get FRESH_USES2))"

	step "LL3: last-used timestamp is stamped"
	[ "$(get FRESH_LASTUSED_SET)" = "1" ] && pass || fail "lastUsed not set"

	step "LL4: unused skill archives, recently-used stays active"
	[ "$(get OLD_STATE)" = "archived" ] && [ "$(get FRESH_STATE)" = "active" ] \
		&& pass || fail "states wrong: old=$(get OLD_STATE) fresh=$(get FRESH_STATE)"

	# The garbage state is the one that leads to deletion, so its
	# threshold is asserted separately from stale/archived rather than
	# folded into them.
	step "LL4b: past the garbage threshold a skill is marked garbage"
	[ "$(get OLD_STATE_GC)" = "garbage" ] && [ "$(get FRESH_STATE_GC)" = "active" ] \
		&& pass || fail "garbage mark wrong: old=$(get OLD_STATE_GC) fresh=$(get FRESH_STATE_GC)"

	step "LL5: archived skills leave the system prompt, active ones stay"
	[ "$(get SYS_OMITS_ARCHIVED)" = "1" ] && [ "$(get SYS_HAS_FRESH)" = "1" ] \
		&& pass || fail "system block wrong"

	step "LL6: pinning revives an archived skill and exempts it"
	[ "$(get PINNED_FLAG)" = "1" ] && [ "$(get PINNED_STATE)" = "active" ] \
		&& pass || fail "pin failed: flag=$(get PINNED_FLAG) state=$(get PINNED_STATE)"
else
	skip "LL2-LL6: BFS usage attributes are Haiku-only"
fi

# ── LL7-LL9: /learn prompt ──────────────────────────────────────────
step "LL7: /learn prompt carries the user's full request verbatim"
[ "$(get LEARN_HAS_REQ)" = "1" ] && pass || fail "request text missing from prompt"

step "LL8: /learn prompt states the 60-char description limit"
[ "$(get LEARN_HAS_60)" = "1" ] && pass || fail "authoring standard missing"

step "LL9: /learn prompt frames work through our tool names"
[ "$(get LEARN_HAS_TOOLS)" = "1" ] && pass || fail "tool framing missing"

step "LL10: bare /learn falls back to distilling the conversation"
[ "$(get LEARN_EMPTY_FALLBACK)" = "1" ] && pass || fail "empty-request fallback missing"

# ── LL11-LL13: source-level wiring checks ───────────────────────────
step "LL11: ComposeSystem is defined in terms of the tiered split"
grep -q "ComposeSystemTiers(flag_system, working_dir)" src/config.cpp \
	&& pass || fail "ComposeSystem no longer delegates to ComposeSystemTiers"

step "LL12: api.cpp spends all four cache breakpoints"
grep -q "kMaxCacheBreakpoints = 4" src/api.cpp \
	&& grep -q "ApplyMessageCacheMarkers" src/api.cpp \
	&& pass || fail "cache breakpoint wiring missing"

step "LL13: stable system prefix is verified before splitting"
grep -q "systemText.compare(0, stable_prefix.size(), stable_prefix) == 0" src/api.cpp \
	&& pass || fail "prefix verification missing — split could corrupt the prompt"

step "LL14: large tool output is spilled to a file, not discarded"
grep -q "CapOutput" src/tools.cpp && grep -q "claude-results" src/tools.cpp \
	&& pass || fail "tool result spilling not wired"

step "LL15: spill path is reported so the model can Read it back"
grep -q "saved to " src/tools.cpp && pass || fail "spill path not surfaced to the model"

step "LL16: iteration budget caps the tool loop"
grep -q "kMaxToolIterations" src/api.cpp \
	&& grep -q "iterations_used >= kMaxToolIterations" src/api.cpp \
	&& pass || fail "iteration budget not enforced"

step "LL17: read-only tools are refunded (not charged to the budget)"
grep -q "tools::IsReadOnly(tname)" src/api.cpp \
	&& grep -q "if (round_was_mutating) ++iterations_used" src/api.cpp \
	&& pass || fail "read-only refund missing"

# ── LL18-LL20: GUI "Tools > Learn a Skill…" wiring ──────────────────
step "LL18: MSG_LEARN_SKILL is defined and handled"
grep -q "MSG_LEARN_SKILL" src/gui_messages.h \
	&& grep -q "case gui::MSG_LEARN_SKILL:" src/chat_window.cpp \
	&& pass || fail "learn message not defined/handled"

step "LL19: the Tools menu offers Learn a Skill and it builds the shared prompt"
# The menu item lives in the window; the turn is launched by the tab
# (ChatTabView::LaunchLearn) and the prompt composed by ChatSession
# (ChatSession::StartLearn) since the ChatWindow split in phases 1a/1b.
grep -q "Learn a Skill" src/chat_window.cpp \
	&& grep -q "learn::BuildPrompt(request)" src/chat_session.cpp \
	&& grep -q "StartLearn(request)" src/chat_tab_view.cpp \
	&& pass || fail "Tools menu item or prompt call missing"

step "LL20: blank input is distinguished from cancel (no accidental turn)"
grep -q "modal->Go(&accepted)" src/chat_tab_view.cpp \
	&& grep -q "if (!accepted) return;" src/chat_tab_view.cpp \
	&& pass || fail "cancel and blank-field are conflated"

step "LL21: RenameModal::Go reads its results before Quit() frees the window"
grep -q "const bool        ok = fAccepted;" src/gui_widgets.cpp \
	&& pass || fail "Go() may read freed state after Quit()"

# ── LL22-LL28: the Skill tool (autonomous invocation) ───────────────
cat > "$WORK/skilltool.cpp" <<'EOF'
#include <iostream>
#include "skills.h"
#include "tools.h"
#include "api.h"
int main(int argc, char** argv) {
	const std::string base = argc > 1 ? argv[1] : ".";
	skills::Load(base + "/skills", base + "/proj/.claude/skills");

	// The Skill tool must be advertised, with a name enum of real skills.
	bool present = false;
	nlohmann::json schema;
	for (const auto& t : tools::Definitions())
		if (t.value("name", "") == "Skill") { present = true; schema = t; }
	std::cout << "TOOL_PRESENT=" << present << "\n";
	std::cout << "ENUM_HAS_FRESH="
		<< (schema.dump().find("fresh-skill") != std::string::npos) << "\n";

	// Loading returns the real body, with {{args}} substituted.
	nlohmann::json in; in["name"] = "fresh-skill"; in["args"] = "ARGVALUE";
	const auto r = tools::Run("Skill", in);
	std::cout << "LOAD_OK=" << (!r.is_error) << "\n";
	std::cout << "BODY_HAS_STEPS="
		<< (r.content.find("Body.") != std::string::npos) << "\n";

	// Unknown skill lists the real ones so the model self-corrects.
	nlohmann::json bad; bad["name"] = "fresh-skil";
	const auto rb = tools::Run("Skill", bad);
	std::cout << "BAD_IS_ERROR=" << rb.is_error << "\n";
	std::cout << "BAD_LISTS_KNOWN="
		<< (rb.content.find("fresh-skill") != std::string::npos) << "\n";

	// Permission gating: plain skill is free, shell-bearing one prompts.
	nlohmann::json plain; plain["name"] = "fresh-skill";
	nlohmann::json shell; shell["name"] = "shell-skill";
	std::cout << "PLAIN_NEEDS_PERM="
		<< tools::RequiresPermission("Skill", plain) << "\n";
	std::cout << "SHELL_NEEDS_PERM="
		<< tools::RequiresPermission("Skill", shell) << "\n";
	std::cout << "PREVIEW_SHOWS_CMD="
		<< (tools::Preview("Skill", shell).find("echo SIDEEFFECT")
			!= std::string::npos) << "\n";

	// Plan mode: Skill stays available but must not execute shell.
	// NB: assert on the command's *output* ("State: SIDEEFFECT"), not the
	// bare word — the "[not run in plan mode: echo SIDEEFFECT]" placeholder
	// legitimately echoes the command text back.
	api::g_plan_mode.store(true);
	const auto rp = tools::Run("Skill", shell);
	std::cout << "PLAN_SUPPRESSES_SHELL="
		<< (rp.content.find("State: SIDEEFFECT") == std::string::npos) << "\n";
	std::cout << "PLAN_REPORTS_CMD="
		<< (rp.content.find("not run in plan mode") != std::string::npos) << "\n";
	// Sanity check the assertion itself: outside plan mode the command DOES
	// run, so "State: SIDEEFFECT" must appear. Without this a typo in the
	// needle above would make the security test vacuously pass.
	api::g_plan_mode.store(false);
	const auto rn = tools::Run("Skill", shell);
	std::cout << "NORMAL_RUNS_SHELL="
		<< (rn.content.find("State: SIDEEFFECT") != std::string::npos) << "\n";
	api::g_plan_mode.store(true);
	bool planHasSkill = false;
	for (const auto& t : tools::Definitions())
		if (t.value("name", "") == "Skill") planHasSkill = true;
	std::cout << "PLAN_KEEPS_SKILL=" << planHasSkill << "\n";
	api::g_plan_mode.store(false);
	return 0;
}
EOF

mkdir -p "$WORK/skills/shell-skill"
cat > "$WORK/skills/shell-skill/SKILL.md" <<'EOF'
---
name: shell-skill
description: Report something via the shell.
---
# Shell Skill
State: !`echo SIDEEFFECT`
EOF

step "compile Skill-tool test driver"
P_OBJS=$(ls build/*.o | grep -vE "main\.o|app_main_gui\.o|gui_" | tr '\n' ' ')
g++ -std=c++17 -Isrc $JSON_CFLAGS "$WORK/skilltool.cpp" $P_OBJS \
	$BE_LIB -lcurl -lssl -lcrypto -ledit -o "$WORK/skilltool" 2>/dev/null \
	|| { fail "Skill-tool driver failed to compile"; \
	     echo "=== Results: $PASS passed, $((FAIL)) failed, $SKIP skipped ==="; exit 1; }
pass

SREPORT=$("$WORK/skilltool" "$WORK")
sget() { echo "$SREPORT" | grep "^$1=" | cut -d= -f2-; }

step "LL22: the Skill tool is advertised with an enum of installed skills"
[ "$(sget TOOL_PRESENT)" = "1" ] && [ "$(sget ENUM_HAS_FRESH)" = "1" ] \
	&& pass || fail "Skill tool missing or enum not populated"

step "LL23: loading a skill returns the real body with {{args}} substituted"
[ "$(sget LOAD_OK)" = "1" ] && [ "$(sget BODY_HAS_STEPS)" = "1" ] \
	&& pass || fail "skill body not returned"

step "LL24: an unknown skill errors and lists the real ones"
[ "$(sget BAD_IS_ERROR)" = "1" ] && [ "$(sget BAD_LISTS_KNOWN)" = "1" ] \
	&& pass || fail "unknown-skill path does not self-correct"

step "LL25: only shell-bearing skills require permission"
[ "$(sget PLAIN_NEEDS_PERM)" = "0" ] && [ "$(sget SHELL_NEEDS_PERM)" = "1" ] \
	&& pass || fail "permission gating wrong: plain=$(sget PLAIN_NEEDS_PERM) shell=$(sget SHELL_NEEDS_PERM)"

step "LL26: the permission preview shows the exact command to be run"
[ "$(sget PREVIEW_SHOWS_CMD)" = "1" ] && pass || fail "preview does not show the command"

step "LL27: plan mode reports shell commands instead of running them"
[ "$(sget PLAN_SUPPRESSES_SHELL)" = "1" ] && [ "$(sget PLAN_REPORTS_CMD)" = "1" ] \
	&& [ "$(sget NORMAL_RUNS_SHELL)" = "1" ] \
	&& pass || fail "plan mode executed shell, or the assertion is vacuous"

step "LL28: Skill survives the plan-mode read-only tool filter"
[ "$(sget PLAN_KEEPS_SKILL)" = "1" ] && pass || fail "Skill stripped in plan mode"

# ── LL29-LL30: GUI skills menu ──────────────────────────────────────
step "LL29: the GUI Tools menu has a Skills submenu wired to a handler"
grep -q "MSG_RUN_SKILL" src/gui_messages.h \
	&& grep -q "case gui::MSG_RUN_SKILL:" src/chat_window.cpp \
	&& grep -q "_RefreshSkillMenu" src/chat_window.cpp \
	&& pass || fail "GUI skills menu not wired"

step "LL30: the GUI confirms before running a shell-bearing skill"
grep -q "skills::BodyRunsShell(name)" src/chat_tab_view.cpp \
	&& pass || fail "GUI runs shell-bearing skills without confirmation"

# ── LL31-LL33: diagnostics reports skill visibility ─────────────────
cat > "$WORK/diag.cpp" <<'EOF'
#include <iostream>
#include "skills.h"
#include "diagnostics.h"
int main(int argc, char** argv) {
	const std::string base = argc > 1 ? argv[1] : ".";
	skills::Load(base + "/skills", base + "/proj/.claude/skills");
	const std::string r = diagnostics::BuildReport("m", base, "0.0.0");
	std::cout << "HAS_SECTION="
		<< (r.find("Agent Skills") != std::string::npos) << "\n";
	std::cout << "LISTS_SKILL="
		<< (r.find("fresh-skill") != std::string::npos) << "\n";
	std::cout << "FLAGS_SHELL="
		<< (r.find("runs shell on expand") != std::string::npos) << "\n";
	std::cout << "EXPLAINS_HIDDEN="
		<< (r.find("hidden from Claude:") != std::string::npos) << "\n";
	std::cout << "HAS_NODESC_REASON="
		<< (r.find("no description in frontmatter") != std::string::npos) << "\n";
	std::cout << "HAS_COUNT="
		<< (r.find("advertised to Claude") != std::string::npos) << "\n";
	return 0;
}
EOF

# A skill with no description is invisible to Claude but otherwise looks
# fine on disk — exactly the case the report has to explain.
mkdir -p "$WORK/skills/nodesc-skill"
printf -- '---\nname: nodesc-skill\n---\n# No description\n' \
	> "$WORK/skills/nodesc-skill/SKILL.md"

step "compile diagnostics test driver"
g++ -std=c++17 -Isrc $JSON_CFLAGS "$WORK/diag.cpp" $P_OBJS \
	$BE_LIB -lcurl -lssl -lcrypto -ledit -o "$WORK/diag" 2>/dev/null \
	|| { fail "diagnostics driver failed to compile"; \
	     echo "=== Results: $PASS passed, $((FAIL)) failed, $SKIP skipped ==="; exit 1; }
pass

DREPORT=$("$WORK/diag" "$WORK")
dget() { echo "$DREPORT" | grep "^$1=" | cut -d= -f2-; }

step "LL31: diagnostics has an Agent Skills section listing installed skills"
[ "$(dget HAS_SECTION)" = "1" ] && [ "$(dget LISTS_SKILL)" = "1" ] \
	&& pass || fail "skills section missing from the report"

step "LL32: diagnostics flags skills that run shell on expand"
[ "$(dget FLAGS_SHELL)" = "1" ] && pass || fail "shell-bearing skill not flagged"

step "LL33: diagnostics explains why a skill is hidden from Claude"
[ "$(dget EXPLAINS_HIDDEN)" = "1" ] && [ "$(dget HAS_NODESC_REASON)" = "1" ] \
	&& [ "$(dget HAS_COUNT)" = "1" ] \
	&& pass || fail "report does not explain prompt exclusion"

step "LL34: the CLI exposes the same report via /doctor"
grep -q 'cmd == "/doctor"' src/commands.cpp \
	&& grep -q "diagnostics::BuildReport" src/commands.cpp \
	&& grep -q '"/doctor"' src/session.cpp \
	&& pass || fail "/doctor not wired into the CLI"

# ── LL35-LL38: skill-authoring guidance (closing the learning loop) ──
cat > "$WORK/guidance.cpp" <<'EOF'
#include <iostream>
#include "skills.h"
#include "config.h"
int main(int argc, char** argv) {
	const std::string base = argc > 1 ? argv[1] : ".";

	// With skills installed: both the index and the guidance are present.
	skills::Load(base + "/skills", base + "/proj/.claude/skills");
	const std::string withSkills = skills::SystemBlock();
	std::cout << "WITH_HAS_INDEX="
		<< (withSkills.find("Available skills") != std::string::npos) << "\n";
	std::cout << "WITH_HAS_GUIDANCE="
		<< (withSkills.find("Creating skills:") != std::string::npos) << "\n";

	// Bare install: no index, but guidance must still appear — otherwise
	// the loop can never bootstrap from zero skills.
	skills::Load(base + "/no-such-dir-a", base + "/no-such-dir-b");
	const std::string bare = skills::SystemBlock();
	std::cout << "BARE_NO_INDEX="
		<< (bare.find("Available skills") == std::string::npos) << "\n";
	std::cout << "BARE_HAS_GUIDANCE="
		<< (bare.find("Creating skills:") != std::string::npos) << "\n";

	// Create-by-default: the model is told to write the skill rather
	// than to ask first. The prompt-to-confirm arrived exactly when the
	// user had moved on, so skills that should have existed did not.
	std::cout << "IS_CREATE_BY_DEFAULT="
		<< (bare.find("without asking") != std::string::npos) << "\n";
	// The guardrails that make automatic creation safe: do not duplicate
	// an existing skill, and tell the user what was saved.
	std::cout << "HAS_DEDUPE_RULE="
		<< (bare.find("near-duplicate") != std::string::npos) << "\n";
	// Role scoping must be explained, or every skill lands shared.
	std::cout << "HAS_ROLE_RULE="
		<< (bare.find("role:") != std::string::npos) << "\n";
	// Maintenance half of the loop.
	std::cout << "HAS_MAINTENANCE="
		<< (bare.find("wrong, outdated") != std::string::npos) << "\n";
	// The do-not-capture guardrails. Without these the create-by-default
	// instruction will happily fossilise a dead end or an environment
	// quirk into a permanent, self-imposed constraint.
	std::cout << "HAS_NO_ENV="
		<< (bare.find("environment-specific breakage") != std::string::npos) << "\n";
	std::cout << "HAS_NO_NEGATIVE="
		<< (bare.find("does not work") != std::string::npos) << "\n";
	std::cout << "HAS_NO_FAILED="
		<< (bare.find("did NOT get working") != std::string::npos) << "\n";
	// Extend-before-create, so the library does not fill with duplicates.
	std::cout << "HAS_PREFERENCE_ORDER="
		<< (bare.find("earliest of these that fits") != std::string::npos) << "\n";
	// The 60-char rule must be restated here, since this is the path that
	// bypasses /learn's embedded authoring standards.
	std::cout << "HAS_60_RULE="
		<< (bare.find("60 characters") != std::string::npos) << "\n";

	// The guidance belongs in the cached stable tier, not the volatile one.
	const auto tiers = config::ComposeSystemTiers("", "/tmp");
	std::cout << "GUIDANCE_IN_STABLE="
		<< (tiers.stable.find("Creating skills:") != std::string::npos) << "\n";
	std::cout << "GUIDANCE_NOT_VOLATILE="
		<< (tiers.volatileTier.find("Creating skills:") == std::string::npos) << "\n";
	return 0;
}
EOF

step "compile skill-guidance test driver"
g++ -std=c++17 -Isrc $JSON_CFLAGS "$WORK/guidance.cpp" $P_OBJS \
	$BE_LIB -lcurl -lssl -lcrypto -ledit -o "$WORK/guidance" 2>/dev/null \
	|| { fail "guidance driver failed to compile"; \
	     echo "=== Results: $PASS passed, $((FAIL)) failed, $SKIP skipped ==="; exit 1; }
pass

GREPORT=$("$WORK/guidance" "$WORK")
gget() { echo "$GREPORT" | grep "^$1=" | cut -d= -f2-; }

step "LL35: guidance ships alongside the skill index when skills exist"
[ "$(gget WITH_HAS_INDEX)" = "1" ] && [ "$(gget WITH_HAS_GUIDANCE)" = "1" ] \
	&& pass || fail "index or guidance missing when skills are installed"

step "LL36: guidance is present on a bare install (loop can bootstrap)"
[ "$(gget BARE_NO_INDEX)" = "1" ] && [ "$(gget BARE_HAS_GUIDANCE)" = "1" ] \
	&& pass || fail "a fresh install never learns that skills can be created"

step "LL37: guidance creates by default, with dedupe, roles, maintenance and the 60-char rule"
[ "$(gget IS_CREATE_BY_DEFAULT)" = "1" ] && [ "$(gget HAS_DEDUPE_RULE)" = "1" ] \
	&& [ "$(gget HAS_ROLE_RULE)" = "1" ] && [ "$(gget HAS_MAINTENANCE)" = "1" ] \
	&& [ "$(gget HAS_60_RULE)" = "1" ] \
	&& pass || fail "guidance is missing a constraint"

step "LL38: guidance sits in the cached stable tier (no per-turn cost)"
[ "$(gget GUIDANCE_IN_STABLE)" = "1" ] && [ "$(gget GUIDANCE_NOT_VOLATILE)" = "1" ] \
	&& pass || fail "guidance is in the volatile tier — would break the cache"

step "LL38b: the always-on guidance carries the do-not-capture guardrails"
[ "$(gget HAS_NO_ENV)" = "1" ] && [ "$(gget HAS_NO_NEGATIVE)" = "1" ] \
	&& [ "$(gget HAS_NO_FAILED)" = "1" ] \
	&& pass || fail "create-by-default without guardrails — can fossilise dead ends"

step "LL38c: the always-on guidance states extend-before-create"
[ "$(gget HAS_PREFERENCE_ORDER)" = "1" ] \
	&& pass || fail "no preference order — the library will fill with duplicates"

# ── LL39-LL46: the authoring quality gate (skills::Validate) ─────────
cat > "$WORK/gate.cpp" <<'EOF'
#include <iostream>
#include <string>
#include "skills.h"

// A body that satisfies the advisory checks, so each test below isolates
// the one rule it is about.
static std::string GoodBody() {
	return "## When to use\nWhen the thing breaks.\n\n## Steps\n1. Run it.\n";
}

static bool HasRule(const std::vector<skills::Finding>& f, const std::string& r) {
	for (const auto& x : f) if (x.rule == r) return true;
	return false;
}
static bool RuleBlocks(const std::vector<skills::Finding>& f, const std::string& r) {
	for (const auto& x : f) if (x.rule == r) return x.blocking;
	return false;
}

int main(int argc, char** argv) {
	// NB: not "<work>/gate" — that is this binary's own path, and mkdir
	// would hit a file.
	const std::string dir = (argc > 1 ? std::string(argv[1]) : ".") + "/gate-lib";

	// Clean skill: no findings at all.
	const auto ok = skills::Validate("deploy-arm64-package",
		"Use when publishing an arm64 hpkg to the Pi repo.", GoodBody());
	std::cout << "CLEAN_EMPTY=" << ok.empty() << "\n";
	std::cout << "CLEAN_NOT_BLOCKING=" << !skills::HasBlocking(ok) << "\n";

	// Description over the 60-char index budget: BLOCKING, because it is
	// paid for in the cached prefix of every future request.
	const std::string longDesc(61, 'x');
	const auto d = skills::Validate("a-skill", longDesc, GoodBody());
	std::cout << "DESC_BLOCKS=" << RuleBlocks(d, "description-length") << "\n";
	// Exactly at the limit is fine — an off-by-one here would reject
	// every correctly-sized description.
	const auto d60 = skills::Validate("a-skill", std::string(60, 'x'), GoodBody());
	std::cout << "DESC_60_OK=" << !skills::HasBlocking(d60) << "\n";

	// Missing pieces all block.
	std::cout << "NO_DESC_BLOCKS="
		<< skills::HasBlocking(skills::Validate("a-skill", "", GoodBody())) << "\n";
	std::cout << "NO_BODY_BLOCKS="
		<< skills::HasBlocking(skills::Validate("a-skill", "Use when x.", "")) << "\n";
	std::cout << "BAD_NAME_BLOCKS="
		<< skills::HasBlocking(skills::Validate("../etc/passwd", "Use when x.",
		                                        GoodBody())) << "\n";
	std::cout << "LONG_NAME_BLOCKS="
		<< skills::HasBlocking(skills::Validate(std::string(65, 'a'),
		                                        "Use when x.", GoodBody())) << "\n";

	// Advisory rules: reported, but never block.
	const auto noSection = skills::Validate("a-skill", "Use when x.",
		"Just do the thing.\n");
	std::cout << "NO_SECTION_WARNS=" << HasRule(noSection, "missing-section") << "\n";
	std::cout << "NO_SECTION_NOT_BLOCKING=" << !skills::HasBlocking(noSection) << "\n";

	const auto market = skills::Validate("a-skill",
		"A powerful way to do things.", GoodBody());
	std::cout << "MARKETING_WARNS="
		<< HasRule(market, "description-marketing") << "\n";

	std::string incident = GoodBody();
	incident += "See #1234 and #2345 and #3456 and #4567 for history.\n";
	const auto inc = skills::Validate("a-skill", "Use when x.", incident);
	std::cout << "INCIDENT_WARNS=" << HasRule(inc, "incident-log-shape") << "\n";

	const auto artifact = skills::Validate("fix-that-one-bug", "Use when x.",
		GoodBody());
	std::cout << "ARTIFACT_WARNS="
		<< HasRule(artifact, "session-artifact-name") << "\n";
	std::cout << "ARTIFACT_NOT_BLOCKING=" << !skills::HasBlocking(artifact) << "\n";

	const auto big = skills::Validate("a-skill", "Use when x.",
		GoodBody() + std::string(25000, 'x'));
	std::cout << "OVERSIZED_WARNS=" << HasRule(big, "oversized-body") << "\n";
	std::cout << "OVERSIZED_NOT_BLOCKING=" << !skills::HasBlocking(big) << "\n";

	// Save() must refuse anything the gate blocks, so no caller can
	// bypass it, and must accept a clean one.
	std::cout << "SAVE_REFUSES_BLOCKED="
		<< skills::Save(dir, "a-skill", longDesc, "", GoodBody()).empty() << "\n";
	const std::string path = skills::Save(dir, "good-skill",
		"Use when the thing breaks.", "", GoodBody());
	std::cout << "SAVE_ACCEPTS_CLEAN=" << (!path.empty()) << "\n";
	// Overwriting an existing skill must also work — rename(2) over an
	// existing file is the path a correction takes.
	std::cout << "RESAVE_OK="
		<< (skills::Save(dir, "good-skill", "Use when x.", "", GoodBody()).empty()
		    ? 0 : 1) << "\n";
	return 0;
}
EOF

step "compile authoring-gate test driver"
g++ -std=c++17 -Isrc $JSON_CFLAGS "$WORK/gate.cpp" $P_OBJS \
	$BE_LIB -lcurl -lssl -lcrypto -ledit -o "$WORK/gate" 2>/dev/null \
	|| { fail "gate driver failed to compile"; \
	     echo "=== Results: $PASS passed, $((FAIL)) failed, $SKIP skipped ==="; exit 1; }
pass

GATE=$("$WORK/gate" "$WORK")
ggate() { echo "$GATE" | grep "^$1=" | cut -d= -f2-; }

step "LL39: a well-formed skill produces no findings at all"
[ "$(ggate CLEAN_EMPTY)" = "1" ] && [ "$(ggate CLEAN_NOT_BLOCKING)" = "1" ] \
	&& pass || fail "a clean skill was flagged"

step "LL40: an over-budget description is BLOCKING (it costs every request)"
[ "$(ggate DESC_BLOCKS)" = "1" ] && pass || fail "overlong description accepted"

step "LL41: a description of exactly 60 chars is accepted (no off-by-one)"
[ "$(ggate DESC_60_OK)" = "1" ] && pass || fail "the limit itself was rejected"

step "LL42: missing name/description/body and unsafe names all block"
[ "$(ggate NO_DESC_BLOCKS)" = "1" ] && [ "$(ggate NO_BODY_BLOCKS)" = "1" ] \
	&& [ "$(ggate BAD_NAME_BLOCKS)" = "1" ] && [ "$(ggate LONG_NAME_BLOCKS)" = "1" ] \
	&& pass || fail "a malformed skill was accepted"

step "LL43: advisory rules are reported but never block the write"
[ "$(ggate NO_SECTION_WARNS)" = "1" ] && [ "$(ggate NO_SECTION_NOT_BLOCKING)" = "1" ] \
	&& [ "$(ggate OVERSIZED_WARNS)" = "1" ] && [ "$(ggate OVERSIZED_NOT_BLOCKING)" = "1" ] \
	&& [ "$(ggate ARTIFACT_NOT_BLOCKING)" = "1" ] \
	&& pass || fail "advisory findings are missing or wrongly blocking"

step "LL44: marketing words, incident-log shape and task-named skills are flagged"
[ "$(ggate MARKETING_WARNS)" = "1" ] && [ "$(ggate INCIDENT_WARNS)" = "1" ] \
	&& [ "$(ggate ARTIFACT_WARNS)" = "1" ] \
	&& pass || fail "quality heuristics not firing"

step "LL45: Save() refuses what the gate blocks and accepts what it clears"
[ "$(ggate SAVE_REFUSES_BLOCKED)" = "1" ] && [ "$(ggate SAVE_ACCEPTS_CLEAN)" = "1" ] \
	&& [ "$(ggate RESAVE_OK)" = "1" ] \
	&& pass || fail "Save() does not enforce the gate, or cannot overwrite"

step "LL46: the atomic write leaves no SKILL.md.tmp behind"
if [ -f "$WORK/gate-lib/good-skill/SKILL.md" ] \
	&& [ ! -f "$WORK/gate-lib/good-skill/SKILL.md.tmp" ]; then pass
else fail "temp file left behind, or SKILL.md missing"; fi

# ── LL47-LL52: post-turn skill review ───────────────────────────────
cat > "$WORK/review.cpp" <<'EOF'
#include <iostream>
#include "skill_review.h"

int main() {
	// The trigger: off at 0, else fires at or above the interval.
	skill_review::SetInterval(10);
	std::cout << "INTERVAL=" << skill_review::Interval() << "\n";
	std::cout << "BELOW=" << skill_review::ShouldReview(9) << "\n";
	std::cout << "AT="    << skill_review::ShouldReview(10) << "\n";
	std::cout << "ABOVE=" << skill_review::ShouldReview(50) << "\n";
	skill_review::SetInterval(0);
	std::cout << "ZERO_OFF=" << skill_review::ShouldReview(1000) << "\n";
	skill_review::SetInterval(-5);
	std::cout << "NEG_CLAMPED=" << skill_review::Interval() << "\n";

	const std::string p = skill_review::BuildPrompt();
	// The exclusions are the whole safety argument of the feature.
	std::cout << "HAS_NOT_WORKING="
		<< (p.find("did not get working") != std::string::npos) << "\n";
	std::cout << "HAS_NEGATIVE_CLAIM="
		<< (p.find("does not work") != std::string::npos) << "\n";
	std::cout << "HAS_ENV="
		<< (p.find("Environment-specific") != std::string::npos) << "\n";
	std::cout << "HAS_TRANSIENT="
		<< (p.find("resolved on retry") != std::string::npos) << "\n";
	// Preference order, so it extends before it creates.
	std::cout << "HAS_PREFERENCE="
		<< (p.find("earliest that fits") != std::string::npos) << "\n";
	std::cout << "HAS_CLASS_NAMING="
		<< (p.find("CLASS of task") != std::string::npos) << "\n";
	// It must be told the tool it actually has, and the enforced limit.
	std::cout << "HAS_WRITESKILL="
		<< (p.find("WriteSkill") != std::string::npos) << "\n";
	std::cout << "HAS_60="
		<< (p.find("60 characters") != std::string::npos) << "\n";
	std::cout << "ALLOWS_NOTHING="
		<< (p.find("Nothing to save.") != std::string::npos) << "\n";
	return 0;
}
EOF

step "compile skill-review test driver"
g++ -std=c++17 -Isrc $JSON_CFLAGS "$WORK/review.cpp" $P_OBJS \
	$BE_LIB -lcurl -lssl -lcrypto -ledit -o "$WORK/review" 2>/dev/null \
	|| { fail "review driver failed to compile"; \
	     echo "=== Results: $PASS passed, $((FAIL)) failed, $SKIP skipped ==="; exit 1; }
pass

RV=$("$WORK/review")
rget() { echo "$RV" | grep "^$1=" | cut -d= -f2-; }

step "LL47: the review trigger fires at the interval, not below it"
[ "$(rget BELOW)" = "0" ] && [ "$(rget AT)" = "1" ] && [ "$(rget ABOVE)" = "1" ] \
	&& pass || fail "trigger boundary wrong"

step "LL48: interval 0 disables the review entirely"
[ "$(rget ZERO_OFF)" = "0" ] && pass || fail "review still fires when disabled"

step "LL49: a negative interval is clamped to off, not treated as always-on"
[ "$(rget NEG_CLAMPED)" = "0" ] && pass || fail "negative interval not clamped"

step "LL50: the review prompt carries every do-not-capture exclusion"
[ "$(rget HAS_NOT_WORKING)" = "1" ] && [ "$(rget HAS_NEGATIVE_CLAIM)" = "1" ] \
	&& [ "$(rget HAS_ENV)" = "1" ] && [ "$(rget HAS_TRANSIENT)" = "1" ] \
	&& pass || fail "an exclusion is missing — the review could fossilise a dead end"

step "LL51: the review prompt states the preference order and class-level naming"
[ "$(rget HAS_PREFERENCE)" = "1" ] && [ "$(rget HAS_CLASS_NAMING)" = "1" ] \
	&& pass || fail "preference order or naming discipline missing"

step "LL52: the review is told its tool, the enforced limit, and that none is an option"
[ "$(rget HAS_WRITESKILL)" = "1" ] && [ "$(rget HAS_60)" = "1" ] \
	&& [ "$(rget ALLOWS_NOTHING)" = "1" ] \
	&& pass || fail "review prompt is missing tool/limit/opt-out framing"

# ── LL53-LL57: source-level wiring for the review and the CLI tool ───
step "LL53: the review fires only from the clean end-of-turn exit"
grep -q "skill_review::ShouldReview(tool_rounds)" src/api.cpp \
	&& grep -q "subagent::StartSkillReview(messages" src/api.cpp \
	&& pass || fail "review not wired into the turn loop"

step "LL54: ALL tool rounds are counted, not just mutating ones"
grep -q "++tool_rounds;" src/api.cpp \
	&& pass || fail "tool_rounds counter missing"

step "LL55: the review's one writer is WriteSkill, gated by Validate()"
grep -q "review_tools.push_back(\"WriteSkill\")" src/subagent.cpp \
	&& grep -q "skills::Validate(sname, desc, body)" src/subagent.cpp \
	&& pass || fail "review writer missing or ungated"

step "LL56: the review runs under plan mode (read-only apart from the writer)"
grep -q "api::ScopedPlanMode plan(true);" src/subagent.cpp \
	&& pass || fail "review not plan-mode confined"

step "LL57: the CLI installs a WriteSkill hook of its own"
grep -q "tools::SetSkillHook" src/session.cpp \
	&& grep -q "skills::HasBlocking(findings)" src/session.cpp \
	&& pass || fail "WriteSkill is still GUI-only"

step "LL58: the interval is applied from config by the shared policy hook"
grep -q "skill_review::SetInterval(cfg.skill_review_interval)" src/config.cpp \
	&& grep -q "skill_review_interval" src/config.h \
	&& pass || fail "config key not wired for both front-ends"

echo
echo "=== Results: $PASS passed, $FAIL failed, $SKIP skipped ==="
[ "$FAIL" -eq 0 ] || exit 1
