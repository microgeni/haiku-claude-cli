#ifndef HAIKU_CLAUDE_CLI_PATH_DROP_H
#define HAIKU_CLAUDE_CLI_PATH_DROP_H

#include <functional>
#include <string>
#include <vector>

// path_drop — recognise dragged/pasted file paths at the start of a
// submitted line.
//
// Tracker drops arrive as plain text on stdin, so an attachment is
// indistinguishable from a typed prompt except by looking at what the
// words resolve to on disk. Two shapes matter:
//
//   /path/a.png /path/b.png        attach both, send no turn
//   /path/a.cpp why does this fail? attach, then ask the question
//
// The file-existence test is injected rather than called directly so
// the splitting logic — which is the fiddly part, with quoting and
// paths containing spaces — can be unit-tested without touching the
// filesystem.
namespace path_drop {

// Returns true when `path` should be treated as an attachable file.
using FilePredicate = std::function<bool(const std::string&)>;

// The production predicate: an absolute path to an existing regular
// file. Deliberately excludes directories — a bare directory prefix
// would turn "/tmp is full" into an attachment plus "is full".
bool IsRegularFile(const std::string& path);

// Peel leading paths off `line`, leaving the rest as the prompt.
//
// Returns false, and touches neither out-parameter, unless at least
// one leading path resolved. `remainder` is empty for a pure drop.
//
// Token boundaries are tried longest-first so a path containing spaces
// still resolves ("/boot/home/My File.txt explain this"). A quoted
// path ends at its closing quote.
//
// Only fires when the line already looks like a path (starts with "/",
// or a quote then "/"), so an ordinary prompt never pays for the scan
// and a slash command is never mistaken for a file.
bool SplitLeadingPaths(const std::string& line,
                       std::vector<std::string>& paths,
                       std::string& remainder,
                       const FilePredicate& isFile = IsRegularFile);

} // namespace path_drop

#endif // HAIKU_CLAUDE_CLI_PATH_DROP_H
