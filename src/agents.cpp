#include "agents.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <sys/stat.h>

#include "paths.h"

namespace agents {

namespace {

// ── Snapshot storage ───────────────────────────────────────────────────
// One cached snapshot per project root, plus the process default for
// threads that never install one (the CLI). Guarded by g_mutex; readers
// take a RegistryPtr copy and then work lock-free off the snapshot, which
// is what keeps a worker thread safe against another window reloading.
std::mutex                        g_mutex;
std::map<std::string, RegistryPtr> g_byProject;
RegistryPtr                       g_default;

// The registry installed on this thread. A window thread installs its
// project's for good; a worker thread installs its session's for a turn.
thread_local RegistryPtr tl_registry;

// Returned by Current() when nothing is loaded at all, so All() can keep
// returning a reference and callers need no null checks.
const Registry& EmptyRegistry() {
	static const Registry empty;
	return empty;
}

std::string slurp(const std::string& path) {
	std::ifstream f(path);
	if (!f.is_open()) return {};
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

std::string trim(const std::string& s) {
	size_t a = 0, b = s.size();
	while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
	return s.substr(a, b - a);
}

std::string unquote(const std::string& s) {
	if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"')
	                   || (s.front() == '\'' && s.back() == '\''))) {
		return s.substr(1, s.size() - 2);
	}
	return s;
}

bool ends_with(const std::string& s, const std::string& suffix) {
	if (suffix.size() > s.size()) return false;
	return s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

void split_frontmatter(const std::string& content,
                       std::string& frontmatter, std::string& body) {
	frontmatter.clear();
	body = content;
	size_t i = 0;
	if (content.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;
	if (content.compare(i, 3, "---") != 0) return;
	const size_t afterMarker = i + 3;
	if (afterMarker < content.size()
	    && content[afterMarker] != '\n' && content[afterMarker] != '\r')
		return;
	const size_t fmStart = content.find('\n', afterMarker);
	if (fmStart == std::string::npos) return;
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
}

// How often a role wants waking, in minutes. Accepts "90" (bare minutes),
// "30m", "2h", "2d", and the words "hourly" / "daily" / "weekly" / "off".
// Anything it does not understand is 0 — never — because a role woken
// when it was not meant to be is worse than one that is never woken at
// all.
int parse_schedule(const std::string& raw) {
	std::string v;
	for (unsigned char c : raw)
		if (!std::isspace(c)) v += static_cast<char>(std::tolower(c));
	// Accept the form this vocabulary is PRINTED in: FormatEvery() renders
	// 120 as "every 2h", and the job dialog pre-fills its interval field
	// with exactly that, so without this a job on any interval but hourly
	// or daily could not be saved again without the user retyping the
	// field — the parser rejected the string its own formatter produced.
	if (v.compare(0, 5, "every") == 0) v.erase(0, 5);
	if (v.empty() || v == "off" || v == "never" || v == "none" || v == "0")
		return 0;
	if (v == "hourly") return 60;
	if (v == "daily")  return 60 * 24;
	if (v == "weekly") return 60 * 24 * 7;

	size_t digits = 0;
	while (digits < v.size() && std::isdigit(static_cast<unsigned char>(v[digits])))
		++digits;
	if (digits == 0) return 0;

	long n = 0;
	try { n = std::stol(v.substr(0, digits)); } catch (...) { return 0; }
	const std::string unit = v.substr(digits);
	if (unit == "h" || unit == "hr" || unit == "hour" || unit == "hours")
		n *= 60;
	// Days, so that a job with a time of day can say "2d" instead of
	// "48h". A time of day is only meaningful on a whole number of days
	// (schedule.h Job::atMin), which made the unit worth having.
	else if (unit == "d" || unit == "day" || unit == "days")
		n *= 60 * 24;
	else if (!(unit.empty() || unit == "m" || unit == "min" || unit == "mins"
	           || unit == "minute" || unit == "minutes"))
		return 0;

	// A floor of one minute, because the tick itself is once a minute:
	// anything finer would mean "every tick" while reading as if it meant
	// something more precise. A ceiling of a week catches a fat-fingered
	// value that would otherwise be indistinguishable from never.
	if (n < 1) return 0;
	if (n > 60 * 24 * 7) return 60 * 24 * 7;
	return static_cast<int>(n);
}

void parse_frontmatter(const std::string& fm, Agent& agent) {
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
		if (key == "name")             agent.name = val;
		else if (key == "description") agent.description = val;
		else if (key == "tools")       agent.tools = val;
		else if (key == "model")       agent.model = val;
		else if (key == "color")       agent.color = val;
		else if (key == "title")       agent.title = val;
		else if (key == "schedule" || key == "every")
			agent.schedule = parse_schedule(val);
		else if (key == "input" || key == "direct_input") {
			std::string v;
			for (unsigned char c : val)
				if (!std::isspace(c))
					v += static_cast<char>(std::tolower(c));
			agent.acceptsInput = (v == "true" || v == "yes" || v == "on"
			                      || v == "1");
			agent.acceptsInputSet = true;
		}
	}
}

void load_agent_file(std::vector<Agent>& out, const std::string& path,
                     const std::string& fileStem) {
	const std::string content = slurp(path);
	if (content.empty()) return;

	Agent agent;
	agent.name = fileStem;  // default; frontmatter overrides
	agent.path = path;
	std::string fm, body;
	split_frontmatter(content, fm, body);
	parse_frontmatter(fm, agent);
	if (agent.name.empty()) agent.name = fileStem;
	// The tech lead is the team's doorway, so it speaks by default: a
	// role FILE that never mentions `input:` still yields a tab the user
	// can type into. An explicit `input: false` is honoured — see
	// Agent::acceptsInput in the header.
	if (!agent.acceptsInputSet && agent.name == "tech-lead")
		agent.acceptsInput = true;
	agent.prompt = trim(body);
	if (agent.prompt.empty()) return;  // a subagent needs a system prompt

	for (auto& existing : out) {
		if (existing.name == agent.name) {
			existing = std::move(agent);
			return;
		}
	}
	out.push_back(std::move(agent));
}

void scan_dir(std::vector<Agent>& out, const std::string& root) {
	DIR* d = opendir(root.c_str());
	if (!d) return;
	const struct dirent* ent;
	while ((ent = readdir(d)) != nullptr) {
		const std::string name = ent->d_name;
		if (!ends_with(name, ".md")) continue;
		const std::string stem = name.substr(0, name.size() - 3);
		load_agent_file(out, root + "/" + name, stem);
	}
	closedir(d);
}

} // namespace


// The public spelling of the frontmatter `schedule:` vocabulary.
//
// Scheduled jobs (schedule.cpp) accept the same intervals a role's
// frontmatter does — "90", "30m", "2h", "hourly", "daily", "off" — by
// calling this rather than growing a second dialect that would drift
// from it. The floor and ceiling, and the rule that anything
// unrecognised is 0 (never), are therefore shared too.
int ParseSchedule(const std::string& raw)
{
	return parse_schedule(raw);
}


// ── Registry ───────────────────────────────────────────────────────────

Registry::Registry(std::vector<Agent> agents)
	: fAgents(std::move(agents))
{
}

const Agent* Registry::Find(const std::string& name) const {
	for (const auto& a : fAgents)
		if (a.name == name) return &a;
	return nullptr;
}

std::vector<std::string> Registry::Names() const {
	std::vector<std::string> out;
	out.reserve(fAgents.size());
	for (const auto& a : fAgents) out.push_back(a.name);
	return out;
}


// ── Loading and installation ───────────────────────────────────────────

RegistryPtr Load(const std::string& userDir, const std::string& projectDir) {
	std::vector<Agent> agents;
	scan_dir(agents, userDir);
	scan_dir(agents, projectDir);

	// A project may define a role the user library already defines — a
	// tailored tech-lead over the generic one is the whole point of the
	// project directory. scan_dir appends, so both copies were kept, and
	// Find() returning the first match of an unstably-sorted vector meant
	// which one answered was unspecified. The project is scanned second,
	// so a later entry wins: keep the last of each name.
	std::stable_sort(agents.begin(), agents.end(),
		[](const Agent& a, const Agent& b) { return a.name < b.name; });
	std::vector<Agent> unique;
	unique.reserve(agents.size());
	for (Agent& a : agents) {
		if (!unique.empty() && unique.back().name == a.name)
			unique.back() = std::move(a);      // project overrides user
		else
			unique.push_back(std::move(a));
	}
	agents = std::move(unique);

	RegistryPtr snapshot = std::make_shared<const Registry>(std::move(agents));
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_byProject[projectDir] = snapshot;
		// Also the process default. Load() has always meant "these are
		// the agents now", and a version that cached a snapshot while
		// leaving Find() empty was a trap: every caller that did not
		// know to install it saw nothing, with no error. The GUI does
		// not depend on this — each window holds its own snapshot and
		// each turn installs its session's — so the default is purely
		// the fallback for threads that install nothing, which is the
		// CLI throughout.
		g_default = snapshot;
	}
	return snapshot;
}

RegistryPtr ForProject(const std::string& projectDir) {
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		auto it = g_byProject.find(projectDir);
		if (it != g_byProject.end()) return it->second;
	}
	// First use of this project: scan it. Done outside the lock — the
	// scan touches the filesystem, and a duplicate concurrent scan is
	// harmless (last writer wins, both snapshots are equivalent).
	return Load(paths::UserAgentsDir(), projectDir);
}

RegistryPtr Current() {
	if (tl_registry) return tl_registry;
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_default;
}

ScopedRegistry::ScopedRegistry(RegistryPtr registry)
	: fPrev(tl_registry)
{
	tl_registry = std::move(registry);
}

ScopedRegistry::~ScopedRegistry() {
	tl_registry = fPrev;
}

void SetProcessDefault(RegistryPtr registry) {
	std::lock_guard<std::mutex> lock(g_mutex);
	g_default = std::move(registry);
}

std::string Save(const Agent& agent, const std::string& dir) {
	if (agent.name.empty() || dir.empty()) return {};
	paths::MkdirP(dir);
	const std::string path = dir + "/" + agent.name + ".md";

	// A value with a colon or leading '#' would be misparsed by the
	// reader above, so quote anything that is not a bare word.
	auto quoted = [](const std::string& v) {
		const bool bare = v.find_first_of(":#\"'\n") == std::string::npos;
		if (bare) return v;
		std::string out = "\"";
		for (char c : v) {
			if (c == '"')       out += '\'';   // the reader does not unescape
			else if (c == '\n') out += ' ';
			else                out += c;
		}
		return out + "\"";
	};

	std::ofstream out(path, std::ios::trunc);
	if (!out) return {};
	out << "---\n";
	out << "name: " << agent.name << "\n";
	if (!agent.title.empty())       out << "title: "       << quoted(agent.title)       << "\n";
	if (!agent.description.empty()) out << "description: " << quoted(agent.description) << "\n";
	if (!agent.model.empty())       out << "model: "       << agent.model               << "\n";
	if (!agent.color.empty())       out << "color: "       << quoted(agent.color)       << "\n";
	if (!agent.tools.empty())       out << "tools: "       << quoted(agent.tools)       << "\n";
	if (agent.schedule > 0)         out << "schedule: "    << agent.schedule << "m\n";
	if (agent.acceptsInput)         out << "input: true\n";
	out << "---\n";
	out << agent.prompt;
	if (agent.prompt.empty() || agent.prompt.back() != '\n') out << "\n";
	return out ? path : std::string();
}

bool Delete(const std::string& path) {
	if (path.empty()) return false;
	return std::remove(path.c_str()) == 0 || errno == ENOENT;
}

// ── Convenience wrappers over Current() ────────────────────────────────

const std::vector<Agent>& All() {
	const RegistryPtr reg = Current();
	return reg ? reg->All() : EmptyRegistry().All();
}

std::vector<std::string> Names() {
	const RegistryPtr reg = Current();
	return reg ? reg->Names() : std::vector<std::string>();
}

const Agent* Find(const std::string& name) {
	const RegistryPtr reg = Current();
	return reg ? reg->Find(name) : nullptr;
}

std::string ResolveModel(const Agent& a, const std::string& parentModel) {
	if (a.model.empty()) return parentModel;
	// Map the common short aliases onto current model ids. A full id is
	// passed through unchanged.
	std::string m = a.model;
	std::string lower = m;
	std::transform(lower.begin(), lower.end(), lower.begin(),
		[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (lower == "haiku")  return "claude-haiku-4-5";
	if (lower == "sonnet") return "claude-sonnet-4-5";
	if (lower == "opus")   return "claude-opus-4-1";
	if (lower == "inherit") return parentModel;
	return m;
}

std::vector<std::string> ToolAllowList(const Agent& a) {
	std::vector<std::string> out;
	std::string token;
	for (char c : a.tools) {
		if (c == ',' || c == ' ' || c == '\t') {
			if (!token.empty()) { out.push_back(token); token.clear(); }
		} else {
			token += c;
		}
	}
	if (!token.empty()) out.push_back(token);
	// StartTask without TaskStatus starts work whose result can never be
	// collected — a role file granted exactly that (2026-09-29) and the
	// scrum master was left unable to read back its own sub-tasks. One is
	// useless without the other, so the grant is taken to include both.
	auto has = [&out](const char* t) {
		for (const std::string& s : out) {
			if (s.size() != std::char_traits<char>::length(t)) continue;
			bool eq = true;
			for (size_t i = 0; eq && i < s.size(); ++i)
				eq = std::tolower(static_cast<unsigned char>(s[i]))
				  == std::tolower(static_cast<unsigned char>(t[i]));
			if (eq) return true;
		}
		return false;
	};
	if (has("StartTask") && !has("TaskStatus")) out.push_back("TaskStatus");
	// The same applies to the schedule's two halves. Schedule's own
	// description tells the caller to list the existing jobs before adding
	// one; a role granted only the mutating half would be unable to, and
	// would create duplicate jobs on different clocks. Managing something
	// you cannot read is not a privilege worth having, so the grant
	// includes the read side. Not the reverse: ScheduleList alone is a
	// perfectly sensible grant, and is what a read-only role should get.
	if (has("Schedule") && !has("ScheduleList")) out.push_back("ScheduleList");
	return out;
}

std::string Registry::SystemBlock() const {
	if (fAgents.empty()) return {};
	std::string block =
		"Available subagents (delegate via the Task tool by setting "
		"subagent_type to the matching name when a task fits its "
		"description):\n";
	for (const auto& a : fAgents) {
		block += "- " + a.name;
		if (!a.description.empty()) block += ": " + a.description;
		block += "\n";
	}
	return block;
}

std::string SystemBlock() {
	const RegistryPtr reg = Current();
	return reg ? reg->SystemBlock() : std::string();
}

} // namespace agents
