#ifndef HAIKU_CLAUDE_CLI_NAME_GEN_H
#define HAIKU_CLAUDE_CLI_NAME_GEN_H

#include <string>

// namegen — a person name for a new team member, instantly and offline.
//
// A person in the sidebar is a long-lived conversation held in a role,
// and giving it a human name is what makes it read as a colleague rather
// than a file. The tables are Swedish-leaning to match where this tool
// lives; they are plain arrays, edit freely. No network, no model call:
// a name must never wait.
namespace namegen {

// "Anna Lindqvist". Uniformly random over the tables; a fresh draw each
// call, so a Generate button can be clicked until one feels right.
std::string Generate();

// Initials for an avatar: "AL" for "Anna Lindqvist", "A" for "Anna",
// "" for "". First letter of the first and last space-separated word.
std::string Initials(const std::string& name);

} // namespace namegen

#endif // HAIKU_CLAUDE_CLI_NAME_GEN_H
