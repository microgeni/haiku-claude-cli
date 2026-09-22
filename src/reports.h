#ifndef HAIKU_CLAUDE_CLI_REPORTS_H
#define HAIKU_CLAUDE_CLI_REPORTS_H

#include <ctime>
#include <string>
#include <vector>

// reports — periodic written reports from the team, as Markdown files.
//
// The third kind of project state, beside sessions and the board, and
// deliberately the simplest. A board task is addressed to someone and has
// a lifecycle; a report is addressed to nobody, is never "done", and only
// accumulates. It is what a role writes down so the user can read later
// what happened without replaying a conversation.
//
// Reports live under <project root>/.claude/reports/, one Markdown file
// each, for the same reason the board lives beside them: this is project
// state and belongs with the project, in the repo if the user wants it
// there. The extension is .md and the body is plain Markdown with no
// wrapper, so the files are worth something outside this program — open
// one in any editor and it reads as a document.
//
// Everything the Reports view lists or sorts on is a BFS attribute
// (all claude:*, indexed by EnsureIndexes): the title, who wrote it,
// when, and whether it has been read. The body is never parsed for
// metadata beyond deriving a title when the writer gave none.
//
// NOTE: <project root>/reports/ is NOT this directory. Projects use that
// name for their own build and bench output (WebPositive2 does), so
// writing here would collide with files this program does not own.
namespace reports {

struct Report {
	std::string path;      // absolute path of the .md file
	std::string title;     // claude:title, else the first heading/line
	std::string author;    // claude:from — who wrote it ("" = the user)
	std::string body;      // the Markdown, as written
	time_t      created  = 0;
	time_t      modified = 0;
	// Absent = unread, so a new report arrives unread by construction and
	// nothing has to be written for the common case.
	bool        read = false;
};

// <root>/.claude/reports — created on first Write.
std::string Dir(const std::string& projectRoot);

// File a report. `markdown` is the body; `title` may be empty, in which
// case it is derived from the first heading or first line. Returns the
// path, or "" on failure.
std::string Write(const std::string& projectRoot, const std::string& markdown,
                  const std::string& author, const std::string& title);

// Every report on a project's board, newest first. `body` is filled:
// reports are small and the view shows one immediately, so the two-step
// List()/Read() split the board needs would buy nothing here.
std::vector<Report> List(const std::string& projectRoot);

// Read one report fully.
bool Read(const std::string& path, Report& out);

bool SetRead(const std::string& path, bool read);
bool Delete(const std::string& path);

// When the most recent report by `author` was filed, or 0 if there is
// none. This is what makes "file one every hour" enforceable: an agent
// has no clock of its own and no memory between turns, so it has to be
// able to ask how long it has been.
time_t LastBy(const std::string& projectRoot, const std::string& author);

// Create the BFS indexes the attributes need, on the volume that holds
// `projectRoot` — not the boot volume, which is routinely a different
// disk. Idempotent; called by Write.
void EnsureIndexes(const std::string& projectRoot);

} // namespace reports

#endif // HAIKU_CLAUDE_CLI_REPORTS_H
