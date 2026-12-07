// docs_catalog.h — the project's documentation, found on disk.
//
// Pure logic, no BeAPI: the Docs view is a READER of files that already
// live in the repository — README, ROADMAP, the docs/ directory — so the
// catalog is nothing but a directory scan with an opinionated order. No
// state is created and nothing is written; the repo is the source of
// truth, exactly as it is for the board and the reports.
#ifndef HAIKU_CLAUDE_CLI_DOCS_CATALOG_H
#define HAIKU_CLAUDE_CLI_DOCS_CATALOG_H

#include <string>
#include <vector>

namespace docs {

struct Doc {
	std::string path;    // absolute (or root-relative) path of the file
	std::string leaf;    // how the project spells it: "README.md",
	                     // "docs/ROADMAP.md" — shown under the title
	std::string title;   // first "# " heading, or the leaf when none
};

// Every markdown document of the project, reading order first:
//
//   ROADMAP   — where the project is going; the reason the view exists
//   README    — what the project is
//   CHANGELOG — what has happened
//   CLAUDE.md — how the project is worked on
//   the rest of the root's *.md, alphabetically
//   docs/*.md, alphabetically
//
// Scanned fresh on every call (a dozen small files); titles read only
// the head of each file. Missing files are simply absent — an empty
// project has an empty catalog, not an error.
std::vector<Doc> Catalog(const std::string& projectRoot);

// The first "# " heading within the head of `path`, or "" when there is
// none. Exposed for the view, which lazily re-reads bodies but not
// titles.
std::string TitleOf(const std::string& path);

} // namespace docs

#endif // HAIKU_CLAUDE_CLI_DOCS_CATALOG_H
