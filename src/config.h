#ifndef HAIKU_CLAUDE_CLI_CONFIG_H
#define HAIKU_CLAUDE_CLI_CONFIG_H

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "history_util.h"  // config::CapHistoryMessages (pure).

// Configuration, credentials, system-prompt composition, history
// persistence, and logging. Everything that turns on-disk state
// (config.json, CLAUDE.md, credentials.json, history.json, log files,
// BFS claude:summary attributes) into the values the rest of the
// program consumes.
namespace config {

using json = nlohmann::json;

// Build-wide constants. Shared so modules that emit version strings,
// set defaults, or attach HTTP headers can reach them without taking
// a dependency on main.cpp.
extern const char* const kVersion;
extern const char* const kDefaultModel;
extern const char* const kApiVersion;
extern const char* const kOAuthBeta;
extern const int         kMaxTokens;

struct Config {
	std::string model;
	int         max_tokens = 0;
	std::string system;  // flawfinder: ignore (member name, not the system() call)
	bool        show_usage              = false;
	bool        logging_enabled         = false;
	// Config key "allow_destructive_tools". When true the session starts
	// in ludicrous mode: every tool permission is auto-approved and the
	// user is never prompted. Legacy spellings "fAllowDestructiveTools"
	// and "fAllowDestructivetools" are still accepted on load.
	bool        allow_destructive_tools = false;
	bool        notify_enabled          = true;
	double      notify_min_duration_sec = 60.0;
	// Auto-compact fires `/compact` when a turn's input token count
	// crosses `compact_auto_threshold` * context_window. 0.0 disables.
	// context_window = 0 auto-detects from the model name.
	double      compact_auto_threshold  = 0.8;
	int         compact_context_window  = 0;
	// Maximum number of messages retained in a saved history file. The
	// oldest are dropped so history.json can't grow without bound on a
	// long single session. 200 ≈ 100 turns. Applied on both save and
	// load. Configurable via the "history_max_messages" config key.
	int         history_max_messages    = 200;
	// Extended-thinking token budget. 0 disables; > 0 enables a visible
	// reasoning block before each reply (see api::g_thinking_budget).
	int         thinking_budget         = 0;
	// Terminal transcript style, config key "cli_layout":
	// "modern" (default) is the glyph grammar — accent rules framing
	// each block, "❯" user echo, one glyph row per tool call, a dim
	// turn footer. "classic" restores the older "[tool: X -> N bytes]"
	// meta lines. Only ever applied to an interactive TTY session; piped
	// and one-shot output stays classic so scripts parsing it are safe.
	std::string cli_layout              = "modern";
	// Editor spawned by Ctrl+G to compose a prompt, config key "editor".
	// Empty falls back to $VISUAL, then $EDITOR, then whichever of a
	// short list of known editors is actually installed — so a machine
	// with neither variable set still gets something sensible rather
	// than a hardcoded guess.
	// Tool rounds a turn must use before its transcript is reviewed for
	// skills worth keeping, config key "skill_review_interval". 0 turns
	// the post-turn review off; see skill_review.h for what it costs.
	int         skill_review_interval   = 10;
	std::string editor;
	json        prices;
	json        hooks;
	json        mcp_servers;
	json        telegram;
};

Config Load();

// Apply the tool-permission policy from config to the api:: globals.
// `allow_destructive_tools` is a deliberate opt-in, so honouring it means
// engaging ludicrous mode outright — the user has already stated they do
// not want to be asked, and should not have to flip the switch again by
// hand every session.
//
// Shared by the CLI and the GUI so the two front-ends cannot drift.
// Returns true if ludicrous mode was engaged, so the caller can say so.
bool ApplyToolPolicy(const Config& cfg);

enum class AuthKind { None, OAuth, ApiKey };

struct Auth {
	AuthKind    kind = AuthKind::None;
	std::string credential;
};

// Resolve authentication in priority order: OAuth tokens (auto-
// refreshed when expired), then ANTHROPIC_API_KEY env var, then a
// stored API key written via SaveApiKey() (GUI login).
Auth ResolveAuth();

// Persist / read / clear an Anthropic API key in a 0600 file at
// <ConfigDir>/api_key. Used by the GUI auth dialog so a key entered
// once is remembered across launches (the env var still wins). Returns
// true on success; LoadApiKey returns "" when none is stored.
bool        SaveApiKey(const std::string& key);
std::string LoadApiKey();
bool        ClearApiKey();

// Compose the effective system prompt: user CLAUDE.md, project
// CLAUDE.md, BFS summary snapshot (Haiku only), then `flag_system`.
// Called per-turn so edits to the CLAUDE.md files take effect
// immediately.
// `working_dir` overrides the working-directory line appended to the
// prompt; pass an empty string to fall back to getcwd().
std::string ComposeSystem(const std::string& flag_system,
                           const std::string& working_dir = {});


// Resolve the directory a session should actually work in, most specific
// first (docs/TABS_PLAN.md §4):
//
//   1. session_dir  — explicitly chosen for this conversation: set in
//                     Settings, restored from a .session file, or supplied
//                     at launch by -w / CLAUDE_WORKING_DIR / Genio's
//                     working_dir. All of these are deliberate, so they
//                     outrank the global default.
//   2. project_dir  — the app-wide project directory (GUI preference),
//                     used by any session that never chose one. This is
//                     what makes a new tab start somewhere sensible.
//   3. ""           — neither set: callers fall back to the process
//                     working directory, which is what the CLI wants
//                     since it chdir()s into the project at startup.
//
// MUST be the only place this precedence is expressed. Resolving it
// independently in two places is how the model ends up being told one
// directory while the tools use another.
std::string ResolveWorkingDir(const std::string& session_dir,
                              const std::string& project_dir);

// Resolve the model a NEW session should start on, most specific first.
// A session that already has a model — one restored from a .session file —
// does not come through here at all: its own stored model wins outright,
// exactly as session_dir does in ResolveWorkingDir. Neither does a new tab
// opened beside an existing one: it inherits the front tab's model, so that
// picking a model and opening a tab beside it keeps that model. This
// function decides where a window's FIRST session starts.
//
//   1. role_model      — the model named in the role's agent definition
//                        (`model:` in its frontmatter). The role is the
//                        most specific statement of what a conversation
//                        is for, so it outranks the project.
//   2. project_default — the default model for this project (Settings ▸
//                        This project). Deliberately chosen for the work
//                        in this window, so it outranks the globals.
//   3. config_model    — when it differs from kDefaultModel, the user
//                        pinned a model in config.json or on the command
//                        line, and that beats a merely remembered one.
//   4. last_used       — the GUI's saved last-used model (gui_prefs).
//   5. kDefaultModel   — nothing chosen anywhere.
//
// MUST be the only place this precedence is expressed. It was previously
// spread across the app's startup, the prefs restore and _NewTab, which is
// how a setting ends up winning on one path and silently losing on another.
std::string ResolveModel(const std::string& role_model,
                         const std::string& project_default,
                         const std::string& config_model,
                         const std::string& last_used);

// The per-project default model — tier 1 of ResolveModel — is stored as a
// BFS attribute on the project root directory rather than in the app's
// prefs (docs/TABS_PLAN.md §12.2). It follows the directory, needs no prefs
// migration, and stays out of the repository: a model preference is the
// user's, not the project's. Both are no-ops off Haiku, where the GUI does
// not build anyway. Writing an empty model removes the attribute.
extern const char* const kProjectDefaultModelAttr;
std::string ReadProjectDefaultModel(const std::string& projectDir);
bool        WriteProjectDefaultModel(const std::string& projectDir,
                                     const std::string& model);

// The system prompt split into two cache tiers, ordered stable-first.
//
// Anthropic's prompt cache matches on an exact prefix: everything up
// to a cache_control breakpoint must be byte-identical to the previous
// request or the cache misses. Splitting lets the large, rarely-changing
// part earn a long-lived cache entry even when the tail changes.
//
//   stable   — user/project CLAUDE.md, the BFS tool guidance + summary
//              snapshot, behaviour guidance, and the skills/agents
//              index. Byte-identical across turns of a session and
//              (mostly) across sessions in the same project, so it
//              survives as a warm prefix. The CLAUDE.md files are
//              re-read every turn and belong here despite being
//              user-editable: they change rarely, so an edit costs one
//              cache miss and then re-warms.
//   volatile — the plan-mode directive (toggled mid-session by /plan
//              and /execute), the -s/--system flag text, and the
//              working-directory line.
//
// Concatenating stable + "\n\n" + volatile reproduces exactly what
// ComposeSystem() returns, so callers that don't care about caching
// can keep using ComposeSystem().
struct SystemTiers {
	std::string stable;
	std::string volatileTier;
};

// Build the tiered system prompt. Same inputs and same joined output
// as ComposeSystem(); only the split point is additional information.
SystemTiers ComposeSystemTiers(const std::string& flag_system,
                                const std::string& working_dir = {});

// The stable tier on its own, for the API client's cache-breakpoint
// placement. api.cpp receives an already-composed system string, so it
// verifies this really is a prefix of that string before splitting it
// into two cacheable blocks — a mismatch (sub-agent prompt, custom
// caller) just falls back to a single block.
std::string StableSystemPrefix();

// Replace invalid UTF-8 bytes (including truncated sequences) with
// U+FFFD so nlohmann::json::dump() never throws type_error.316.
std::string SanitizeUtf8(const std::string& s);

// Load/save the rolling history file. Optional `name` names the
// session (history-<name>.json); empty means the default file.
std::optional<json> LoadHistory(const std::string& name = "");
bool SaveHistory(const json& messages, const std::string& model,
                 const std::string& name = "");

// Set the cap (in messages) applied when saving and loading history.
// Call once at startup from the loaded Config. Values < 1 are ignored
// so a mis-set config key can't silently disable persistence.
void SetHistoryMessageCap(int cap);

// CapHistoryMessages (pure history-array cap) is declared in
// history_util.h, included at the top of this header.

// Logging. InitLogging is a no-op when `enabled` is false; LogLine
// silently drops when the log file isn't open.
void InitLogging(bool enabled);
void LogLine(const std::string& msg);

// Safely single-quote a string for a /bin/sh command line. Any
// embedded `'` is split out as `'\''`.
std::string ShellSingleQuote(const std::string& s);

// Auto-seed a `claude:summary` BFS attribute for a file that has
// none yet. Called after a successful Read tool call so the next
// session can skip the full read. No-op on non-Haiku platforms.
void AutoWriteSummaryIfMissing(const std::string& path,
                                const std::string& content);

// Force a full re-scan of the project's claude:summary attributes,
// replacing the in-process snapshot. Call after /compact so
// summaries written during the session appear in the next turn's
// system prompt. No-op on non-Haiku platforms.
void ReloadBfsSummaries();

// Update the in-process snapshot for a specific set of paths whose
// claude:summary attribute was written or changed during this session.
// O(changed) — avoids a full filesystem walk. No-op on non-Haiku.
void RefreshSummarySnapshot(const std::vector<std::string>& paths);

} // namespace config

#endif
