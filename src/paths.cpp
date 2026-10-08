#include "paths.h"

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <sys/stat.h>

namespace paths {

std::string ConfigDir() {
	// An explicit override wins on every platform. It is how a development
	// build runs in a profile of its own (`make run-dev`) instead of sharing
	// — and, on quit, rewriting — the installed app's gui_prefs.msg,
	// sessions and credentials. Trailing slashes are dropped so every path
	// built from this has one spelling.
	const char* over = std::getenv("CLAUDE_CONFIG_DIR");  // flawfinder: ignore
	if (over != nullptr && *over != '\0') {
		std::string dir = over;
		while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
		return dir;
	}
#ifdef __HAIKU__
	const char* home = std::getenv("HOME");  // flawfinder: ignore
	return std::string(home ? home : "/boot/home") + "/config/settings/claude-cli";
#else
	const char* xdg = std::getenv("XDG_CONFIG_HOME");  // flawfinder: ignore
	if (xdg && *xdg) return std::string(xdg) + "/claude-cli";
	const char* home = std::getenv("HOME");  // flawfinder: ignore
	return std::string(home ? home : ".") + "/.config/claude-cli";
#endif
}

std::string ConfigPath()         { return ConfigDir() + "/config.json"; }
std::string HistoryPath()        { return ConfigDir() + "/history.json"; }

// Sanitise `name` to only alphanumerics, hyphens, and underscores
// so it is safe to embed directly in a filename.
std::string NamedHistoryPath(const std::string& name) {
	std::string safe;
	safe.reserve(name.size());
	for (unsigned char c : name) {
		if (std::isalnum(c) || c == '-' || c == '_') safe += static_cast<char>(c);
		else safe += '_';
	}
	if (safe.empty()) safe = "default";
	return ConfigDir() + "/history-" + safe + ".json";
}

std::string ReplHistoryPath()   { return ConfigDir() + "/repl_history"; }
std::string LogDir()             { return ConfigDir() + "/logs"; }
std::string UserMemoryPath()    { return ConfigDir() + "/CLAUDE.md"; }
std::string ProjectMemoryPath() { return ProjectMemoryPath(std::string()); }

std::string ProjectMemoryPath(const std::string& root) {
	if (root.empty()) return "CLAUDE.md";
	std::string base = root;
	while (base.size() > 1 && base.back() == '/')
		base.pop_back();
	return base + "/CLAUDE.md";
}
std::string Leaf(const std::string& dir) {
	std::string d = dir;
	while (d.size() > 1 && d.back() == '/') d.pop_back();
	const size_t slash = d.find_last_of('/');
	return (slash == std::string::npos) ? d : d.substr(slash + 1);
}
static std::string NormalProject(const std::string& dir) {
	char resolved[PATH_MAX];
	if (!dir.empty() && realpath(dir.c_str(), resolved) != nullptr)
		return resolved;
	std::string d = dir;
	while (d.size() > 1 && d.back() == '/') d.pop_back();
	return d;
}
bool SameProject(const std::string& a, const std::string& b) {
	if (a.empty() || b.empty()) return false;
	return a == b || NormalProject(a) == NormalProject(b);
}
std::string SessionsDir()       { return ConfigDir() + "/sessions"; }
std::string GuiPrefsPath()      { return ConfigDir() + "/gui_prefs.msg"; }
std::string GuiHistoryPath()    { return ConfigDir() + "/gui_history"; }

// Agent Skills (Claude Code parity). Personal skills live under the
// config dir; project skills live in ./.claude/skills, checked into
// the repo so a team shares them. Each skill is a directory named
// <skill-name> containing a SKILL.md entry point.
std::string UserSkillsDir()     { return ConfigDir() + "/skills"; }
std::string ProjectSkillsDir()  { return ".claude/skills"; }

// Subagents (Claude Code parity). Markdown files with YAML
// frontmatter; project definitions override user definitions.
std::string UserAgentsDir()     { return ConfigDir() + "/agents"; }
std::string ProjectAgentsDir()  { return ".claude/agents"; }
std::string ProjectAgentsDir(const std::string& root) {
	if (root.empty()) return ProjectAgentsDir();
	std::string base = root;
	while (base.size() > 1 && base.back() == '/') base.pop_back();
	return base + "/.claude/agents";
}

// See paths.h for the search order and why a miss returns "".
std::string TemplateDir(const std::string& name) {
	if (name.empty()) return {};
	const std::string candidates[] = {
		ConfigDir() + "/templates/" + name,
		"/boot/system/non-packaged/data/claude-cli/templates/" + name,
		"/boot/system/data/claude-cli/templates/" + name,
		"templates/" + name,
	};
	for (const std::string& dir : candidates) {
		struct stat st;
		if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return dir;
	}
	return {};
}

// Walk `path` one component at a time and mkdir each prefix. mkdir(2)
// returning EEXIST is fine — someone (maybe a previous call, maybe the
// user) already created it. Any other error aborts the walk.
bool MkdirP(const std::string& path) {
	std::string accum;
	for (size_t i = 0; i < path.size(); ++i) {
		accum += path[i];
		const bool boundary = (path[i] == '/') || (i + 1 == path.size());
		if (!boundary) continue;
		if (accum.empty() || accum == "/") continue;
		if (mkdir(accum.c_str(), 0700) != 0 && errno != EEXIST) return false;
	}
	return true;
}

bool EnsureParentDir(const std::string& filePath) {
	const auto slash = filePath.rfind('/');
	if (slash == std::string::npos) return true;
	return MkdirP(filePath.substr(0, slash));
}

} // namespace paths
