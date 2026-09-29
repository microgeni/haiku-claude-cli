// team.h — a project's team, read from <project>/.claude/team.
//
// The team file is the only authority for who is on a project's team
// (user directive 2026-09-29: "only use project settings folder"). No
// fallback to the global session store, no merging with live tabs from
// other projects: a project without the file has an empty team.
//
// Format — plain text, one person per line, fields separated by '|':
//
//     # comment
//     Signe Lind | tech-lead | 20260921-193307-signe-lind
//
//   name     the person's name; unique within the file (case-insensitive)
//   role     an agent id from .claude/agents (may be empty)
//   session  the person's conversation: a file name in the GUI sessions
//            directory, with or without ".session", or an absolute path;
//            empty = no conversation yet
//
// Blank lines and lines starting with '#' are ignored; so is a line with
// no name. Whitespace around each field is trimmed.
#ifndef TEAM_H
#define TEAM_H

#include <functional>
#include <string>
#include <vector>

namespace team {

struct Member {
	std::string name;
	std::string role;
	std::string session;   // as written in the file
};

// <project>/.claude/team, or "" when projectDir is empty.
std::string Path(const std::string& projectDir);

// Parse file text. Pure; exposed for tests.
std::vector<Member> Parse(const std::string& text);

// Load the project's team. Missing file or empty projectDir = empty team.
std::vector<Member> Load(const std::string& projectDir);

// Absolute path of a member's session file, or "" if the member has none.
// The file may not exist (deleted, or not restored yet).
std::string SessionPath(const Member& m);

// The member whose session is `sessionPath`, or nullptr.
const Member* FindBySession(const std::vector<Member>& members,
                            const std::string& sessionPath);

// Everyone `who` could mean, best match first: people whose NAME matches,
// then people whose role id matches, then people whose role title
// (`titleOf(role)`) matches. Case-insensitive, whitespace-trimmed; each
// member appears at most once. Returns indices into `members`. A name
// always beats a role, so a person called "Developer" is not shadowed by
// the developer role, and "ask the developer" yields every developer so
// the caller can pick one who is free.
std::vector<size_t> Match(const std::vector<Member>& members,
                          const std::string& who,
                          const std::function<std::string(const std::string&)>&
                              titleOf);

// Remove the member whose session is `sessionPath`, keeping every other
// line byte for byte. False if no such member or on I/O error.
bool Remove(const std::string& projectDir, const std::string& sessionPath);

// Append a line. Creates .claude/ and the file if needed. False on I/O error
// or empty projectDir.
bool Append(const std::string& projectDir, const Member& m);

// Rewrite the name (or role) of the member whose session is `sessionPath`,
// keeping every other line — comments included — byte for byte. False if
// no such member or on I/O error.
bool SetName(const std::string& projectDir, const std::string& sessionPath,
             const std::string& name);
bool SetRole(const std::string& projectDir, const std::string& sessionPath,
             const std::string& role);

}  // namespace team

#endif  // TEAM_H
