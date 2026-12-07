#include "skills.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/stat.h>

#ifdef __HAIKU__
#include <Node.h>
#include <Volume.h>
#include <VolumeRoster.h>
#include <fs_attr.h>
#include <fs_index.h>
#endif

#include "paths.h"

namespace skills {

namespace {

} // namespace

// A loaded skill set: the user library merged with one project's
// .claude/skills. Immutable once published.
//
// This used to be a plain vector that Load() cleared and refilled in
// place, while All() and Find() handed out references into it. Other
// threads read it all the time — every turn composes SystemBlock(), and
// the Skill tool calls Find() — and WriteSkill called Load() from a
// worker thread mid-turn, so one conversation saving a skill could
// reallocate the vector under another's prompt (docs/DEV_RELOAD_PLAN.md
// §0(b)). Same fix as agents::Registry: a snapshot is never modified
// after it is published, only replaced, and readers hold a reference to
// the one they started with.
struct Snapshot {
	std::vector<Skill> skills;
	// The directories Load() scanned. Kept so CollectGarbage can refuse
	// to delete a root: a skill whose dir had somehow become the root
	// itself would take every other skill with it.
	std::string userRoot;
	std::string projectRoot;
};

namespace {

using State    = Snapshot;
using StatePtr = SnapshotPtr;

std::string Key(std::string dir) {
	while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
	return dir;
}

// Guards the published pointers only — g_default and g_byDir: copying a
// shared_ptr is not atomic against assigning it (std::atomic<shared_ptr>
// is C++20). Held for pointer copies, never across I/O.
std::mutex g_stateMutex;
// What a thread with nothing installed sees: the last Load(). This is
// the CLI's whole world, unchanged from before.
StatePtr   g_default = std::make_shared<const State>();
// Every loaded set, by project skills directory. A GUI window is one
// project, so each window — and each turn, which installs its project's
// set — sees its own project's skills, not whichever window loaded last.
std::map<std::string, StatePtr> g_byDir;

// The set installed on this thread for a turn (ScopedSkills), if any.
thread_local StatePtr tl_installed;

// Serialises writers — Load and the telemetry/lifecycle mutators — over
// their whole read-copy-modify-publish, so two of them cannot each copy
// the same snapshot and have the second publish discard the first's
// change. Readers never take it.
std::mutex g_writeMutex;

StatePtr current_set() {
	if (tl_installed) return tl_installed;
	std::lock_guard<std::mutex> lock(g_stateMutex);
	return g_default;
}

// The freshest published copy of the skill living in `dir`, from any
// set. A thread's installed set can be older than the cache (it is held
// for a whole turn), so mutators compute from this, not from it, or two
// uses in one turn would each write uses+1 of the same starting count.
bool latest_by_dir(const std::string& dir, Skill& out) {
	std::lock_guard<std::mutex> lock(g_stateMutex);
	for (const auto& [key, st] : g_byDir)
		for (const Skill& s : st->skills)
			if (s.dir == dir) { out = s; return true; }
	for (const Skill& s : g_default->skills)
		if (s.dir == dir) { out = s; return true; }
	return false;
}

// Apply per-skill changes to EVERY published set holding that skill —
// the user library appears in all of them — replacing the entry, or
// dropping it when the change is nullopt. Sets not holding any of the
// skills are left as they are. Caller holds g_writeMutex.
void republish(const std::map<std::string, std::optional<Skill>>& byDir) {
	auto patch = [&](const StatePtr& st) -> StatePtr {
		bool touched = false;
		for (const Skill& s : st->skills)
			if (byDir.count(s.dir)) { touched = true; break; }
		if (!touched) return st;
		auto next = std::make_shared<State>(*st);
		std::vector<Skill> kept;
		kept.reserve(next->skills.size());
		for (Skill& s : next->skills) {
			const auto it = byDir.find(s.dir);
			if (it == byDir.end())  kept.push_back(std::move(s));
			else if (it->second)    kept.push_back(*it->second);
		}
		next->skills = std::move(kept);
		return next;
	};
	std::lock_guard<std::mutex> lock(g_stateMutex);
	g_default = patch(g_default);
	for (auto& [key, st] : g_byDir) st = patch(st);
}

const Skill* find_in(const State& st, const std::string& name) {
	for (const auto& s : st.skills)
		if (s.name == name) return &s;
	return nullptr;
}

// True when a body carries a !`cmd` marker: a '!' immediately followed
// by a backtick, with a closing backtick somewhere after it — the same
// scan inject_dynamic_context runs.
bool body_runs_shell(const std::string& b) {
	for (size_t i = 0; i + 1 < b.size(); ++i) {
		if (b[i] == '!' && b[i + 1] == '`'
		    && b.find('`', i + 2) != std::string::npos)
			return true;
	}
	return false;
}

// Recursively remove a directory. Files only one level deep in practice
// (SKILL.md plus any supporting files), but written generally because a
// skill is allowed to carry a subdirectory of scripts.
bool remove_directory_tree(const std::string& path) {
	DIR* d = opendir(path.c_str());
	if (d == nullptr) return false;

	const struct dirent* ent;
	while ((ent = readdir(d)) != nullptr) {
		const std::string name = ent->d_name;
		if (name == "." || name == "..") continue;
		const std::string child = path + "/" + name;

		struct stat st {};
		if (lstat(child.c_str(), &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) remove_directory_tree(child);
		else                     ::remove(child.c_str());
	}
	closedir(d);
	return ::rmdir(path.c_str()) == 0;
}

// BFS attribute names for usage telemetry. Kept in the claude:
// namespace so they never collide with BEOS:* or user attributes.
const char* const kAttrUses     = "claude:skill_uses";
const char* const kAttrLastUsed = "claude:skill_lastused";
const char* const kAttrState    = "claude:skill_state";
const char* const kAttrPinned   = "claude:skill_pinned";

const char* const kStateActive   = "active";
const char* const kStateStale    = "stale";
const char* const kStateArchived = "archived";
// The only state that leads to deletion, and only via CollectGarbage().
const char* const kStateGarbage  = "garbage";

// The role whose skills belong in the prompt on this thread. Empty means
// "no role installed", which shows everything — the CLI's behaviour.
thread_local std::string tl_role;
thread_local bool        tl_roleSet = false;

// Path to the SKILL.md that carries a skill's attributes.
std::string skill_file(const Skill& s) { return s.dir + "/SKILL.md"; }

#ifdef __HAIKU__

// Read the usage attributes off a skill's SKILL.md. Missing attributes
// leave the corresponding fields at their defaults, so a skill that has
// never been invoked simply reads as zero uses / never used.
void read_usage_attrs(Skill& s) {
	BNode node(skill_file(s).c_str());
	if (node.InitCheck() != B_OK) return;

	int32 uses = 0;
	if (node.ReadAttr(kAttrUses, B_INT32_TYPE, 0, &uses, sizeof(uses))
			== static_cast<ssize_t>(sizeof(uses)))
		s.uses = uses;

	int64 last = 0;
	if (node.ReadAttr(kAttrLastUsed, B_INT64_TYPE, 0, &last, sizeof(last))
			== static_cast<ssize_t>(sizeof(last)))
		s.lastUsed = static_cast<time_t>(last);

	attr_info info {};
	if (node.GetAttrInfo(kAttrState, &info) == B_OK && info.size > 0) {
		std::string val(static_cast<size_t>(info.size), '\0');
		if (node.ReadAttr(kAttrState, B_STRING_TYPE, 0, &val[0],
				static_cast<size_t>(info.size)) > 0) {
			// Stored with a trailing NUL; trim it.
			const size_t nul = val.find('\0');
			if (nul != std::string::npos) val.resize(nul);
			s.state = val;
		}
	}

	bool pinned = false;
	if (node.ReadAttr(kAttrPinned, B_BOOL_TYPE, 0, &pinned, sizeof(pinned))
			== static_cast<ssize_t>(sizeof(pinned)))
		s.pinned = pinned;
}

// Write the state attribute back to disk.
void write_state_attr(const Skill& s, const char* state) {
	BNode node(skill_file(s).c_str());
	if (node.InitCheck() != B_OK) return;
	node.WriteAttr(kAttrState, B_STRING_TYPE, 0, state, std::strlen(state) + 1);
}

#else  // !__HAIKU__

void read_usage_attrs(Skill&) {}
void write_state_attr(const Skill&, const char*) {}

#endif

std::string slurp(const std::string& path) {
	std::ifstream f(path);
	if (!f.is_open()) return {};
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

bool is_dir(const std::string& path) {
	struct stat st {};
	return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Trim leading/trailing ASCII whitespace.
std::string trim(const std::string& s) {
	size_t a = 0, b = s.size();
	while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
	return s.substr(a, b - a);
}

// Strip optional matching surrounding quotes from a YAML scalar.
std::string unquote(const std::string& s) {
	if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"')
	                   || (s.front() == '\'' && s.back() == '\''))) {
		return s.substr(1, s.size() - 2);
	}
	return s;
}

bool truthy(const std::string& v) {
	std::string s = v;
	std::transform(s.begin(), s.end(), s.begin(),
		[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s == "true" || s == "yes" || s == "1" || s == "on";
}

// Split a SKILL.md file into (frontmatter, body). When the file opens
// with a `---` line, everything up to the next `---` line is treated as
// YAML frontmatter and the remainder is the body. Otherwise the whole
// file is the body and frontmatter is empty.
void split_frontmatter(const std::string& content,
                       std::string& frontmatter, std::string& body) {
	frontmatter.clear();
	body = content;
	// Must start with --- on the very first line.
	size_t i = 0;
	// Skip a leading UTF-8 BOM if present.
	if (content.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;
	if (content.compare(i, 3, "---") != 0) return;
	const size_t afterMarker = i + 3;
	// Require the marker to be its own line.
	if (afterMarker < content.size()
	    && content[afterMarker] != '\n' && content[afterMarker] != '\r')
		return;
	const size_t fmStart = content.find('\n', afterMarker);
	if (fmStart == std::string::npos) return;
	// Find the closing --- on its own line.
	size_t pos = fmStart + 1;
	while (pos < content.size()) {
		size_t eol = content.find('\n', pos);
		const std::string line = content.substr(pos,
			eol == std::string::npos ? std::string::npos : eol - pos);
		if (trim(line) == "---") {
			frontmatter = content.substr(fmStart + 1, pos - (fmStart + 1));
			body = (eol == std::string::npos) ? std::string{}
			                                  : content.substr(eol + 1);
			return;
		}
		if (eol == std::string::npos) break;
		pos = eol + 1;
	}
	// No closing marker — treat the whole thing as body.
}

// Parse the handful of frontmatter keys we care about. This is a
// deliberately small flat key: value parser (not a full YAML engine).
void parse_frontmatter(const std::string& fm, Skill& skill) {
	std::istringstream iss(fm);
	std::string line;
	while (std::getline(iss, line)) {
		const std::string t = trim(line);
		if (t.empty() || t[0] == '#') continue;
		const size_t colon = t.find(':');
		if (colon == std::string::npos) continue;
		std::string key = trim(t.substr(0, colon));
		std::string val = unquote(trim(t.substr(colon + 1)));
		std::transform(key.begin(), key.end(), key.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (key == "name")                          skill.name = val;
		else if (key == "description")              skill.description = val;
		else if (key == "role")                     skill.role = val;
		else if (key == "allowed-tools")            skill.allowedTools = val;
		else if (key == "disable-model-invocation") skill.disableModelInvocation = truthy(val);
	}
}

// Run a shell command and capture stdout (used for !`cmd` injection).
// Errors collapse to a short note rather than aborting the expansion.
std::string capture_command(const std::string& cmd) {
	std::array<char, 4096> buf {};
	std::string out;
	FILE* pipe = ::popen(cmd.c_str(), "r");  // flawfinder: ignore
	if (!pipe) return "[skill: command failed to start: " + cmd + "]";
	size_t total = 0;
	constexpr size_t kMax = 64 * 1024;
	while (size_t n = std::fread(buf.data(), 1, buf.size(), pipe)) {
		out.append(buf.data(), n);
		total += n;
		if (total >= kMax) { out += "\n[... truncated]"; break; }
	}
	::pclose(pipe);
	// Trim a single trailing newline for tidy inlining.
	if (!out.empty() && out.back() == '\n') out.pop_back();
	return out;
}

// Replace every {{args}} marker in `body` with `args`.
std::string substitute_args(const std::string& body, const std::string& args) {
	const std::string marker = "{{args}}";
	std::string out;
	out.reserve(body.size() + args.size());
	size_t i = 0;
	while (i < body.size()) {
		if (body.compare(i, marker.size(), marker) == 0) {
			out += args;
			i += marker.size();
		} else {
			out += body[i++];
		}
	}
	return out;
}

// Replace dynamic-context lines of the form  !`shell command`  with the
// command's stdout. The marker is a backtick-delimited command preceded
// by `!`. Multiple may appear; each is expanded independently.
std::string inject_dynamic_context(const std::string& body, bool runShell) {
	std::string out;
	out.reserve(body.size());
	size_t i = 0;
	while (i < body.size()) {
		// Look for the literal sequence: ! `
		if (body[i] == '!' && i + 1 < body.size() && body[i + 1] == '`') {
			const size_t cmdStart = i + 2;
			const size_t close = body.find('`', cmdStart);
			if (close != std::string::npos) {
				const std::string cmd = body.substr(cmdStart, close - cmdStart);
				if (runShell) {
					out += capture_command(cmd);
				} else {
					// Plan mode / read-only: show what would have run
					// rather than running it.
					out += "[not run in plan mode: " + cmd + "]";
				}
				i = close + 1;
				continue;
			}
		}
		out += body[i++];
	}
	return out;
}

// Load one skill directory. Returns true when a SKILL.md was found
// and registered (or replaced an existing same-named entry).
bool load_skill_dir(const std::string& dir, const std::string& dirName,
                    std::vector<Skill>& out) {
	const std::string skillFile = dir + "/SKILL.md";
	const std::string content = slurp(skillFile);
	if (content.empty()) return false;

	Skill skill;
	skill.dir  = dir;
	skill.name = dirName;  // default; frontmatter `name` overrides
	std::string fm, body;
	split_frontmatter(content, fm, body);
	parse_frontmatter(fm, skill);
	if (skill.name.empty()) skill.name = dirName;
	skill.body = body;
	// If the description is empty, fall back to the first non-blank
	// body paragraph so the model still has a hint.
	if (skill.description.empty()) {
		std::istringstream iss(body);
		std::string line;
		while (std::getline(iss, line)) {
			const std::string t = trim(line);
			if (!t.empty() && t[0] != '#') { skill.description = t; break; }
		}
	}

	// Pull in usage telemetry so callers (listings, SystemBlock) can
	// see counts and lifecycle state without a second pass.
	read_usage_attrs(skill);

	// Replace any existing entry with the same name (project overrides
	// user because the project dir is scanned second).
	for (auto& existing : out) {
		if (existing.name == skill.name) {
			existing = std::move(skill);
			return true;
		}
	}
	out.push_back(std::move(skill));
	return true;
}

void scan_dir(const std::string& root, std::vector<Skill>& out) {
	DIR* d = opendir(root.c_str());
	if (!d) return;
	const struct dirent* ent;
	while ((ent = readdir(d)) != nullptr) {
		const std::string name = ent->d_name;
		if (name == "." || name == "..") continue;
		const std::string sub = root + "/" + name;
		if (is_dir(sub)) load_skill_dir(sub, name, out);
	}
	closedir(d);
}

} // namespace

SnapshotPtr Load(const std::string& userDir, const std::string& projectDir) {
	// Built off to the side and published whole: a reader sees the old
	// set or the new one, never a half-scanned one.
	auto next = std::make_shared<State>();
	next->userRoot    = Key(userDir);
	next->projectRoot = Key(projectDir);
	std::lock_guard<std::mutex> writer(g_writeMutex);
	// User first, project second so project entries override.
	scan_dir(userDir, next->skills);
	scan_dir(projectDir, next->skills);
	std::sort(next->skills.begin(), next->skills.end(),
		[](const Skill& a, const Skill& b) { return a.name < b.name; });
	StatePtr published = std::move(next);
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		g_default = published;
		g_byDir[published->projectRoot] = published;
	}
	// A turn that reloads its OWN project (WriteSkill) must see the result
	// for the rest of the turn — "usable now" is the promise that tool
	// makes. Only this thread's view moves; ScopedSkills restores the
	// previous one when the turn ends.
	if (tl_installed && tl_installed->projectRoot == published->projectRoot)
		tl_installed = published;
	return published;
}

SnapshotPtr ForProject(const std::string& projectRoot) {
	// No project = the user library alone (cached under the empty key).
	// Not the process default: that is whatever was loaded last, which is
	// exactly the cross-window leak this function exists to prevent.
	const std::string dir = SkillsDirFor(projectRoot);
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		const auto it = g_byDir.find(dir);
		if (it != g_byDir.end()) return it->second;
	}
	// First sight of this project: scan it. Note Load() also makes it the
	// process default, as any Load() does.
	return Load(paths::UserSkillsDir(), dir);
}

ScopedSkills::ScopedSkills(SnapshotPtr set)
	: fPrev(tl_installed)
{
	tl_installed = std::move(set);
}

ScopedSkills::~ScopedSkills()
{
	tl_installed = std::move(fPrev);
}

std::vector<Skill> All() { return current_set()->skills; }

std::vector<std::string> Names() {
	const StatePtr st = current_set();
	std::vector<std::string> out;
	out.reserve(st->skills.size());
	for (const auto& s : st->skills) out.push_back(s.name);
	return out;
}

std::optional<Skill> Find(const std::string& name) {
	const StatePtr st = current_set();
	if (const Skill* s = find_in(*st, name)) return *s;
	return std::nullopt;
}

bool BodyRunsShell(const std::string& name) {
	const StatePtr st = current_set();
	const Skill* s = find_in(*st, name);
	return s != nullptr && body_runs_shell(s->body);
}

std::string Expand(const std::string& name, const std::string& args, bool& found,
                   bool runShell) {
	const std::optional<Skill> s = Find(name);
	if (!s) { found = false; return {}; }
	found = true;
	// Telemetry before expansion: an invocation counts even if a
	// !`cmd` line inside the body later fails.
	RecordUse(name);
	std::string expanded = substitute_args(s->body, args);
	expanded = inject_dynamic_context(expanded, runShell);
	return trim(expanded);
}

ScopedRole::ScopedRole(const std::string& role)
	: fPrev(tl_role), fPrevSet(tl_roleSet)
{
	tl_role    = role;
	tl_roleSet = true;
}

ScopedRole::~ScopedRole()
{
	tl_role    = fPrev;
	tl_roleSet = fPrevSet;
}

std::string CurrentRole() {
	return tl_roleSet ? tl_role : std::string();
}

bool InScopeForRole(const Skill& skill, const std::string& role) {
	// A skill with no role of its own is shared, so it is always in
	// scope. This is what keeps every pre-existing skill working
	// unchanged: none of them declare a role.
	if (skill.role.empty()) return true;
	// A person with no role sees only the shared ones — a named skill
	// belongs to somebody.
	if (role.empty()) return false;

	auto lower = [](std::string v) {
		for (char& c : v)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return v;
	};
	return lower(skill.role) == lower(role);
}

std::string SystemBlock() {
	std::string block;
	bool anyRunsShell = false;
	const StatePtr st = current_set();   // one consistent set for the whole block
	for (const auto& s : st->skills) {
		if (s.disableModelInvocation) continue;
		if (s.description.empty()) continue;
		// Archived skills stay on disk and stay invocable by name, but
		// are dropped from the system prompt — carrying a skill nobody
		// has used in months costs tokens on every single request.
		if (s.state == kStateArchived) continue;
		// Garbage is on its way out; advertising it would invite a use
		// that revives something already judged dead.
		if (s.state == kStateGarbage) continue;
		// Another role's skill. Still invocable by name (Find() is not
		// scoped), but kept out of this person's index — the whole point
		// of roles is that a Developer's procedures are not a Designer's
		// concern, and every line here costs tokens on every request.
		if (tl_roleSet && !InScopeForRole(s, tl_role)) continue;
		block += "- " + s.name + ": " + s.description + "\n";
		if (body_runs_shell(s.body)) anyRunsShell = true;
	}

	std::string out;

	// ── Index of what exists (omitted when nothing is invocable) ──────
	if (!block.empty()) {
		out += "Available skills — reusable procedures for specific tasks:\n";
		out += block;
		out += "\nThese one-line descriptions are an index, NOT the procedure. "
			   "When a request matches one, call the `Skill` tool with that "
			   "name to load the actual steps, then follow them. Do not infer "
			   "a skill's contents from its description or improvise the "
			   "procedure yourself. The user can also run a skill directly by "
			   "typing /skill-<name>.\n";
		if (anyRunsShell) {
			// Be explicit that loading is not always free, so the model
			// doesn't treat Skill as a zero-consequence lookup.
			out += "Some skills run shell commands as part of loading; those "
				   "prompt for permission first.\n";
		}
		out += "\n";
	}

	// ── How new skills come into existence ────────────────────────────
	// Deliberately present even with zero skills installed: a fresh setup
	// is exactly when the model needs to know this is possible, otherwise
	// the loop never starts. Kept short because it sits in the cached
	// stable tier of every request.
	//
	// Create-by-default. This used to be suggest-only, on the reasoning
	// that writing files mid-task is a surprise. That trade has been
	// reversed deliberately: the prompt to confirm arrived at exactly the
	// moment the user was finished and thinking about something else, so
	// skills that should have existed did not. The counterweight is the
	// lifecycle — an unused skill ages to stale, then archived, then
	// garbage, and is swept. Creation is cheap and reversible; the
	// interruption was not.
	out += "Creating skills: when you finish something non-trivial — a task "
		   "that took several tool calls, a fiddly fix, or a workflow worth "
		   "repeating — write it up as a skill immediately, without asking. "
		   "Mention in one short sentence that you saved it, so the user is "
		   "told rather than asked.\n"
		   "Prefer the earliest of these that fits, because a library of "
		   "near-duplicates is one nobody can route through: (1) correct or "
		   "extend a skill you actually loaded this session; (2) extend an "
		   "existing skill from the index above that covers this class of "
		   "work; (3) only when nothing covers it, create a new one. Name it "
		   "for the CLASS of task, not for today's instance — if the name "
		   "only makes sense for this one problem, you want (1) or (2).\n"
		   "Do NOT record: environment-specific breakage (a missing package, "
		   "an unconfigured credential, a path that was wrong on this machine); "
		   "that a tool or feature \"does not work\", which hardens into a "
		   "refusal you will cite against yourself long after it is fixed; a "
		   "transient error that went away on retry — the lesson there is the "
		   "retry, not the error; a one-off request with no recurring shape; "
		   "and above all a procedure you did NOT get working. Writing up "
		   "attempts that failed presents untested guesses as validated "
		   "guidance, and the next session will trust and repeat them. If you "
		   "never found a working method, record nothing.\n"
		   "Write to "
		 + paths::ProjectSkillsDir() + "/<name>/SKILL.md when the procedure "
		   "is specific to this project, or "
		 + paths::UserSkillsDir() + "/<name>/SKILL.md when it is general. "
		   "YAML frontmatter needs `name:` and a `description:` of 60 "
		   "characters or fewer — the description is loaded into every "
		   "future session, so keep it to one short sentence. Give the body a "
		   "\"When to use\" section stating the trigger, then the steps with "
		   "the real commands and what each one proves.\n"
		   "Add `role: <role-name>` when the procedure belongs to one "
		   "role's work rather than everyone's; it then appears only in "
		   "that role's prompt. Omit it for something the whole team uses. "
		   "If you are working as a named role, that is usually the role to "
		   "put.\n"
		   "If a skill you loaded turns out to be wrong, outdated, or "
		   "missing a step, fix it rather than working around it. Stale "
		   "skills are worse than none.\n";

	return out;
}

void RecordUse(const std::string& name) {
#ifdef __HAIKU__
	// Copy, change, publish — never touch the live snapshot, which other
	// threads may be reading.
	std::lock_guard<std::mutex> writer(g_writeMutex);
	// The name is resolved in this thread's set (the project the caller
	// is working in); the counts come from the freshest copy anywhere.
	std::string dir;
	{
		const StatePtr st = current_set();
		const Skill* found = find_in(*st, name);
		if (!found) return;
		dir = found->dir;
	}
	Skill updated;
	if (!latest_by_dir(dir, updated)) return;
	Skill* target = &updated;

	BNode node(skill_file(*target).c_str());
	if (node.InitCheck() != B_OK) return;

	const int32 uses = target->uses + 1;
	const int64 now  = static_cast<int64>(::time(nullptr));
	node.WriteAttr(kAttrUses, B_INT32_TYPE, 0, &uses, sizeof(uses));
	node.WriteAttr(kAttrLastUsed, B_INT64_TYPE, 0, &now, sizeof(now));

	target->uses     = uses;
	target->lastUsed = static_cast<time_t>(now);

	// Using a skill revives it: a stale or archived skill that just
	// proved useful should not stay demoted until the next sweep.
	// Using a skill revives it from any dormant state, garbage included:
	// that is precisely the rescue the mark/sweep gap exists for.
	if (target->state == kStateStale || target->state == kStateArchived
	    || target->state == kStateGarbage) {
		node.WriteAttr(kAttrState, B_STRING_TYPE, 0,
			kStateActive, std::strlen(kStateActive) + 1);
		target->state = kStateActive;
	}
	republish({ { dir, updated } });
#else
	(void)name;
#endif
}

int ApplyLifecycle(int staleAfterDays, int archiveAfterDays,
                   int garbageAfterDays) {
#ifdef __HAIKU__
	if (staleAfterDays <= 0 || archiveAfterDays <= 0) return 0;
	// A non-positive garbage threshold disables the mark entirely, which
	// is how a caller opts out of deletion while keeping stale/archive.
	const bool markGarbage = garbageAfterDays > 0;

	const time_t now = ::time(nullptr);
	int changed = 0;

	std::lock_guard<std::mutex> writer(g_writeMutex);
	std::map<std::string, std::optional<Skill>> updates;
	const StatePtr st = current_set();
	for (const Skill& inSet : st->skills) {
		Skill s;
		if (!latest_by_dir(inSet.dir, s)) s = inSet;
		// Pinned skills opt out of all automatic transitions.
		if (s.pinned) continue;

		// A skill that has never been invoked ages from its file
		// mtime, not from epoch — otherwise every newly authored
		// skill would be archived the moment it is written.
		time_t reference = s.lastUsed;
		if (reference == 0) {
			struct stat st {};
			if (stat(skill_file(s).c_str(), &st) == 0) reference = st.st_mtime;
			else continue;
		}

		const double ageDays = std::difftime(now, reference) / 86400.0;
		const char*  want    = kStateActive;
		if (markGarbage && ageDays >= garbageAfterDays) want = kStateGarbage;
		else if (ageDays >= archiveAfterDays)           want = kStateArchived;
		else if (ageDays >= staleAfterDays)             want = kStateStale;

		// Treat an unset state as "active" so a no-op sweep writes nothing.
		const std::string current = s.state.empty() ? kStateActive : s.state;
		if (current == want) continue;

		write_state_attr(s, want);
		s.state = want;
		updates[s.dir] = s;
		++changed;
	}
	if (changed > 0) republish(updates);
	return changed;
#else
	(void)staleAfterDays; (void)archiveAfterDays; (void)garbageAfterDays;
	return 0;
#endif
}


// Remove every skill already marked "garbage".
//
// Deliberately narrow: it deletes nothing it did not find in that exact
// state, so the decision of WHAT dies belongs entirely to ApplyLifecycle
// and this is only the executioner. Pinned skills are skipped twice over
// — they never reach the state, and are re-checked here anyway, because
// the cost of that redundancy is nothing and the cost of deleting a
// pinned skill is somebody's work.
std::vector<std::string> CollectGarbage() {
	std::vector<std::string> removed;
#ifdef __HAIKU__
	std::lock_guard<std::mutex> writer(g_writeMutex);
	const StatePtr current = current_set();
	std::map<std::string, std::optional<Skill>> removedDirs;
	for (const auto& s : current->skills) {
		if (s.state != kStateGarbage) continue;
		if (s.pinned) continue;

		// The skill IS its directory, so that is what goes. Refuse
		// anything that does not look like one: a skill whose dir is
		// empty or is the skills root itself would take every other
		// skill with it.
		if (s.dir.empty() || s.name.empty()) continue;
		if (s.dir == current->userRoot || s.dir == current->projectRoot) continue;

		if (remove_directory_tree(s.dir)) {
			removed.push_back(s.name);
			removedDirs[s.dir] = std::nullopt;   // gone from every set
		}
	}

	// Anything removed is gone from disk, so the in-memory registry now
	// lies. Drop the entries rather than making every caller re-Load().
	if (!removedDirs.empty()) republish(removedDirs);
#endif
	return removed;
}

bool SetPinned(const std::string& name, bool pinned) {
#ifdef __HAIKU__
	std::lock_guard<std::mutex> writer(g_writeMutex);
	const StatePtr st = current_set();
	for (const Skill& inSet : st->skills) {
		if (inSet.name != name) continue;
		Skill s;
		if (!latest_by_dir(inSet.dir, s)) s = inSet;
		BNode node(skill_file(s).c_str());
		if (node.InitCheck() != B_OK) return false;
		node.WriteAttr(kAttrPinned, B_BOOL_TYPE, 0, &pinned, sizeof(pinned));
		s.pinned = pinned;
		// Pinning a demoted skill restores it immediately; the user is
		// saying it matters regardless of how long it has sat unused.
		if (pinned && (s.state == kStateStale || s.state == kStateArchived
		               || s.state == kStateGarbage)) {
			write_state_attr(s, kStateActive);
			s.state = kStateActive;
		}
		republish({ { s.dir, s } });
		return true;
	}
	return false;
#else
	(void)name; (void)pinned;
	return false;
#endif
}

std::string SkillsDirFor(const std::string& projectRoot) {
	if (projectRoot.empty()) return {};
	std::string base = projectRoot;
	while (base.size() > 1 && base.back() == '/') base.pop_back();
	return base + "/.claude/skills";
}


bool ValidName(const std::string& name) {
	if (name.empty() || name.size() > kMaxNameLength) return false;
	if (name.front() == '.' || name.front() == '-') return false;
	if (name.find("..") != std::string::npos) return false;
	for (unsigned char c : name) {
		const bool ok = std::isalnum(c) || c == '-' || c == '_';
		if (!ok) return false;
	}
	return true;
}


namespace {

// Case-insensitive substring search, for the prose checks below.
bool contains_ci(const std::string& hay, const std::string& needle) {
	if (needle.size() > hay.size()) return false;
	auto lower = [](unsigned char c) {
		return static_cast<char>(std::tolower(c));
	};
	for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
		size_t j = 0;
		for (; j < needle.size(); ++j)
			if (lower(hay[i + j]) != lower(needle[j])) break;
		if (j == needle.size()) return true;
	}
	return false;
}

// Count "#1234"-shaped issue/PR references. A body thick with them is
// narrating one incident rather than stating a rule that outlives it.
int count_issue_refs(const std::string& body) {
	int n = 0;
	for (size_t i = 0; i < body.size(); ++i) {
		if (body[i] != '#') continue;
		// Not a markdown heading: those sit at the start of a line.
		if (i == 0 || body[i - 1] == '\n') continue;
		size_t digits = 0;
		while (i + 1 + digits < body.size()
		       && std::isdigit(static_cast<unsigned char>(body[i + 1 + digits])))
			++digits;
		if (digits >= 3 && digits <= 6) ++n;
		i += digits;
	}
	return n;
}

} // namespace


std::vector<Finding> Validate(const std::string& name,
                              const std::string& description,
                              const std::string& body) {
	std::vector<Finding> blocking;
	std::vector<Finding> advisory;

	// ── Blocking: the skill cannot be written at all ──────────────────
	if (name.empty()) {
		blocking.push_back({true, "name-missing", "a skill needs a name."});
	} else if (name.size() > kMaxNameLength) {
		blocking.push_back({true, "name-length",
			"name is " + std::to_string(name.size()) + " characters; the limit is "
			+ std::to_string(kMaxNameLength) + "."});
	} else if (!ValidName(name)) {
		blocking.push_back({true, "name-format",
			"\"" + name + "\" is not a usable skill name. It becomes a directory "
			"and a /slash-command, so use lower-case words joined by hyphens: "
			"letters, digits, '-' and '_' only, not starting with '.' or '-'."});
	}

	if (description.empty()) {
		blocking.push_back({true, "description-missing",
			"a skill needs a one-line description saying WHEN to reach for it; "
			"that line is the only thing a future session sees before deciding "
			"to load the skill."});
	} else if (description.size() > kMaxDescriptionLength) {
		blocking.push_back({true, "description-length",
			"description is " + std::to_string(description.size())
			+ " characters; the limit is " + std::to_string(kMaxDescriptionLength)
			+ ". It is loaded into the cached prefix of every future request, so "
			"the cost is paid by every session forever. Cut it to one short "
			"trigger phrase."});
	}

	if (body.empty()) {
		blocking.push_back({true, "body-missing", "a skill needs a body."});
	} else if (body.size() > kMaxBodyChars) {
		blocking.push_back({true, "body-length",
			"body is " + std::to_string(body.size()) + " characters; the hard limit "
			"is " + std::to_string(kMaxBodyChars) + ". Keep the always-on steps "
			"here and move depth into separate files in the skill directory."});
	}

	// ── Advisory: written, but say so ─────────────────────────────────
	if (body.size() > kBodySoftBudgetChars && body.size() <= kMaxBodyChars) {
		advisory.push_back({false, "oversized-body",
			"body is " + std::to_string(body.size()) + " characters (~"
			+ std::to_string(body.size() / 4) + " tokens). The Skill tool loads all "
			"of it and it then rides in context for the rest of the session. The "
			"standard is about 200 lines; move topic depth into its own file in the "
			"skill directory and point at it from the body."});
	}

	if (!body.empty() && !contains_ci(body, "when to use")) {
		advisory.push_back({false, "missing-section",
			"no \"When to use\" section. A skill needs its trigger conditions "
			"stated near the top, or the next session cannot tell whether this is "
			"the right procedure."});
	}

	static const char* kMarketing[] = {
		"powerful", "comprehensive", "seamless", "advanced", "cutting-edge",
		"state-of-the-art", "revolutionary", "robust",
	};
	for (const char* word : kMarketing) {
		if (contains_ci(description, word)) {
			advisory.push_back({false, "description-marketing",
				std::string("description contains \"") + word + "\". State the "
				"trigger, not adjectives — the description is routing signal, not "
				"a pitch."});
			break;
		}
	}

	const int refs = count_issue_refs(body);
	if (refs >= 4) {
		advisory.push_back({false, "incident-log-shape",
			std::to_string(refs) + " issue/PR references in the body. This reads as "
			"the history of one incident rather than a rule. Write the "
			"generalisable step and why it works; the rule has to stand without "
			"the story."});
	}

	// A name that only makes sense for today's task produces a library
	// nobody can navigate: fifty skills whose triggers all overlap. This
	// is advice, not a refusal — some genuinely narrow procedures are
	// worth keeping, and existing skills are not retroactively wrong.
	for (const char* prefix : {"fix-", "debug-", "audit-"}) {
		const std::string p = prefix;
		if (name.size() > p.size() && name.compare(0, p.size(), p) == 0) {
			advisory.push_back({false, "session-artifact-name",
				"\"" + name + "\" is named after one task rather than a class of "
				"work. If the name only makes sense for today's problem, prefer "
				"extending the skill that already governs this kind of task."});
			break;
		}
	}

	blocking.insert(blocking.end(), advisory.begin(), advisory.end());
	return blocking;
}


bool HasBlocking(const std::vector<Finding>& findings) {
	for (const Finding& f : findings)
		if (f.blocking) return true;
	return false;
}


std::string FormatFindings(const std::vector<Finding>& findings) {
	std::string out;
	for (const Finding& f : findings)
		out += "- " + f.rule + ": " + f.message + "\n";
	return out;
}


std::string Save(const std::string& skillsDir, const std::string& name,
                 const std::string& description, const std::string& role,
                 const std::string& body) {
	if (skillsDir.empty()) return {};
	// Backstop: no path may write a skill the gate would reject. Callers
	// that want to explain the refusal call Validate() themselves first.
	if (HasBlocking(Validate(name, description, body))) return {};

	const std::string dir = skillsDir + "/" + name;
	paths::MkdirP(dir);
	const std::string path = dir + "/SKILL.md";

	// A value containing a colon, a quote or a newline would not survive
	// the reader above, which splits on the first ':' and takes the rest
	// of the line. Fold newlines and quote when in doubt — a description
	// is one line by definition.
	auto oneLine = [](const std::string& v) {
		std::string out;
		for (char c : v) out += (c == '\n' || c == '\r') ? ' ' : c;
		// Collapse the runs of spaces that folding may have produced.
		std::string collapsed;
		bool prevSpace = false;
		for (char c : out) {
			const bool space = (c == ' ' || c == '\t');
			if (space && prevSpace) continue;
			collapsed += space ? ' ' : c;
			prevSpace = space;
		}
		while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
		return collapsed;
	};
	auto quoted = [&oneLine](const std::string& v) {
		const std::string one = oneLine(v);
		if (one.find_first_of(":#\"'") == std::string::npos) return one;
		std::string out = "\"";
		for (char c : one) out += (c == '"') ? '\'' : c;   // no unescaping on read
		return out + "\"";
	};

	// Write to a sibling temp file and rename into place. The reader of
	// this file is every future session, and a crash mid-write would
	// leave a procedure that still parses but stops halfway — the one
	// corruption nobody would notice until a session followed it.
	const std::string tmp = path + ".tmp";
	{
		std::ofstream out(tmp, std::ios::trunc);
		if (!out) return {};
		out << "---\n";
		out << "name: " << name << "\n";
		if (!description.empty()) out << "description: " << quoted(description) << "\n";
		if (!role.empty())        out << "role: "        << quoted(role)        << "\n";
		out << "---\n\n";
		out << body;
		if (body.empty() || body.back() != '\n') out << "\n";
		out.flush();
		if (!out) { std::remove(tmp.c_str()); return {}; }
	}
	if (std::rename(tmp.c_str(), path.c_str()) != 0) {
		std::remove(tmp.c_str());
		return {};
	}
	return path;
}


void EnsureUsageIndexes() {
#ifdef __HAIKU__
	BVolume    vol;
	BVolumeRoster roster;
	if (roster.GetBootVolume(&vol) != B_OK) return;
	const dev_t dev = vol.Device();
	// fs_create_index returns an error when the index already exists;
	// that is the expected steady state, so the result is ignored.
	fs_create_index(dev, kAttrUses,     B_INT32_TYPE,  0);
	fs_create_index(dev, kAttrLastUsed, B_INT64_TYPE,  0);
	fs_create_index(dev, kAttrState,    B_STRING_TYPE, 0);
#endif
}

} // namespace skills
