// team.cpp — see team.h. Pure C++ (std + POSIX) so it unit-tests off Haiku.
#include "team.h"

#include "paths.h"

#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace team {

namespace {

std::string Trim(const std::string& s)
{
	size_t b = 0, e = s.size();
	while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
	while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
	return s.substr(b, e - b);
}

// Split one line into up to three trimmed fields. False for a comment,
// blank line or a line with no name.
bool ParseLine(const std::string& line, Member& m)
{
	const std::string t = Trim(line);
	if (t.empty() || t[0] == '#') return false;
	std::string f[3];
	size_t start = 0;
	for (int i = 0; i < 3; ++i) {
		const size_t bar = (i < 2) ? t.find('|', start) : std::string::npos;
		f[i] = Trim(t.substr(start, bar == std::string::npos ? std::string::npos
		                                                     : bar - start));
		if (bar == std::string::npos) break;
		start = bar + 1;
	}
	if (f[0].empty()) return false;
	m = { f[0], f[1], f[2] };
	return true;
}

// A field as it may be written: '|' separates fields and a line break
// ends the record, so either one inside a name would silently shift the
// role into the session column or split one person into two. Names come
// from the user (Rename Person) and from the model (roles), so this is
// enforced at the one point every write passes through.
std::string CleanField(const std::string& s)
{
	std::string out;
	out.reserve(s.size());
	for (char c : s) {
		if (c == '|') out += '/';
		else if (c == '\n' || c == '\r' || c == '\t') out += ' ';
		else out += c;
	}
	return Trim(out);
}

std::string Format(const Member& m)
{
	return CleanField(m.name) + " | " + CleanField(m.role) + " | "
		+ CleanField(m.session);
}

bool ReadAll(const std::string& path, std::string& out)
{
	std::ifstream in(path);
	if (!in) return false;
	std::ostringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

std::string Lower(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// Rewrite the line whose session resolves to sessionPath via `edit`, which
// returns false to drop the line altogether.
template <typename Edit>
bool EditBySession(const std::string& projectDir, const std::string& sessionPath,
                   Edit edit)
{
	const std::string path = Path(projectDir);
	std::string text;
	if (path.empty() || sessionPath.empty() || !ReadAll(path, text)) return false;
	std::istringstream in(text);
	std::string line, out;
	bool found = false;
	while (std::getline(in, line)) {
		Member m;
		if (!found && ParseLine(line, m) && SessionPath(m) == sessionPath) {
			found = true;
			if (!edit(m)) continue;
			line = Format(m);
		}
		out += line + "\n";
	}
	if (!found) return false;
	const std::string tmp = path + ".tmp";
	{
		std::ofstream o(tmp, std::ios::trunc);
		if (!(o << out)) return false;
	}
	return std::rename(tmp.c_str(), path.c_str()) == 0;
}

}  // namespace


std::string Path(const std::string& projectDir)
{
	if (projectDir.empty()) return std::string();
	std::string base = projectDir;
	while (base.size() > 1 && base.back() == '/') base.pop_back();
	return base + "/.claude/team";
}


std::vector<Member> Parse(const std::string& text)
{
	std::vector<Member> members;
	std::istringstream in(text);
	std::string line;
	while (std::getline(in, line)) {
		Member m;
		if (ParseLine(line, m)) members.push_back(std::move(m));
	}
	return members;
}


std::vector<Member> Load(const std::string& projectDir)
{
	std::string text;
	const std::string path = Path(projectDir);
	if (path.empty() || !ReadAll(path, text)) return {};
	return Parse(text);
}


std::string SessionPath(const Member& m)
{
	if (m.session.empty()) return std::string();
	if (m.session[0] == '/') return m.session;
	std::string file = m.session;
	const std::string ext = ".session";
	if (file.size() < ext.size()
	    || file.compare(file.size() - ext.size(), ext.size(), ext) != 0)
		file += ext;
	return paths::SessionsDir() + "/" + file;
}


const Member* FindBySession(const std::vector<Member>& members,
                            const std::string& sessionPath)
{
	if (sessionPath.empty()) return nullptr;
	for (const Member& m : members)
		if (SessionPath(m) == sessionPath) return &m;
	return nullptr;
}


std::vector<size_t> Match(const std::vector<Member>& members,
                          const std::string& who,
                          const std::function<std::string(const std::string&)>&
                              titleOf)
{
	std::vector<size_t> out;
	const std::string want = Lower(Trim(who));
	if (want.empty()) return out;
	std::vector<bool> taken(members.size(), false);
	auto pass = [&](auto matches) {
		for (size_t i = 0; i < members.size(); ++i)
			if (!taken[i] && matches(members[i])) {
				taken[i] = true;
				out.push_back(i);
			}
	};
	pass([&](const Member& m) { return Lower(m.name) == want; });
	pass([&](const Member& m) { return !m.role.empty() && Lower(m.role) == want; });
	if (titleOf) {
		pass([&](const Member& m) {
			if (m.role.empty()) return false;
			const std::string title = titleOf(m.role);
			return !title.empty() && Lower(title) == want;
		});
	}
	return out;
}


bool Remove(const std::string& projectDir, const std::string& sessionPath)
{
	return EditBySession(projectDir, sessionPath,
	                     [](Member&) { return false; });
}


bool Append(const std::string& projectDir, const Member& m)
{
	const std::string path = Path(projectDir);
	if (path.empty() || CleanField(m.name).empty()) return false;
	mkdir(path.substr(0, path.rfind('/')).c_str(), 0755);   // .claude/
	std::string text;
	const bool exists = ReadAll(path, text);
	std::ofstream o(path, std::ios::app);
	if (!o) return false;
	if (!exists)
		o << "# Team: one person per line — name | role | session\n"
		     "# role = agent id in .claude/agents; session = file in the "
		     "claude-cli sessions directory (empty = none yet)\n";
	else if (!text.empty() && text.back() != '\n')
		o << "\n";
	o << Format(m) << "\n";
	return static_cast<bool>(o);
}


bool SetName(const std::string& projectDir, const std::string& sessionPath,
             const std::string& name)
{
	// An empty name would write a line Parse() skips: the person would
	// vanish from the team while their conversation lived on.
	if (CleanField(name).empty()) return false;
	return EditBySession(projectDir, sessionPath,
	                     [&](Member& m) { m.name = name; return true; });
}


bool SetRole(const std::string& projectDir, const std::string& sessionPath,
             const std::string& role)
{
	return EditBySession(projectDir, sessionPath,
	                     [&](Member& m) { m.role = role; return true; });
}

}  // namespace team
