// docs_catalog.cpp — see docs_catalog.h.

#include "docs_catalog.h"

#include <algorithm>
#include <cctype>
#include <dirent.h>
#include <fstream>
#include <sys/stat.h>

namespace docs {

namespace {

// Case-insensitive "is this file NAME.md (or exactly NAME)?", so ReadMe.md
// and README.md rank alike.
std::string UpperStem(const std::string& leaf)
{
	std::string stem = leaf;
	const size_t slash = stem.rfind('/');
	if (slash != std::string::npos) stem = stem.substr(slash + 1);
	const size_t dot = stem.rfind('.');
	if (dot != std::string::npos) stem = stem.substr(0, dot);
	for (char& c : stem)
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	return stem;
}

// Reading order. ROADMAP leads wherever it lives — the user's call: it
// is the document the view exists for.
int RankOf(const std::string& leaf)
{
	const std::string stem = UpperStem(leaf);
	const bool inDocs = leaf.compare(0, 5, "docs/") == 0;
	if (stem == "ROADMAP")   return 0;
	if (stem == "README")    return 1;
	if (stem == "CHANGELOG") return 2;
	if (stem == "CLAUDE")    return 3;
	return inDocs ? 5 : 4;
}

bool IsMarkdown(const std::string& name)
{
	if (name.size() < 4 || name[0] == '.') return false;
	std::string ext = name.substr(name.size() - 3);
	for (char& c : ext)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return ext == ".md";
}

void ScanDir(const std::string& dir, const std::string& prefix,
             std::vector<Doc>& out)
{
	DIR* d = opendir(dir.c_str());
	if (d == nullptr) return;
	while (const dirent* e = readdir(d)) {
		const std::string name = e->d_name;
		if (!IsMarkdown(name)) continue;
		const std::string path = dir + "/" + name;
		struct stat st;
		if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
		Doc doc;
		doc.path = path;
		doc.leaf = prefix + name;
		doc.title = TitleOf(path);
		if (doc.title.empty()) doc.title = doc.leaf;
		out.push_back(std::move(doc));
	}
	closedir(d);
}

} // namespace


std::string TitleOf(const std::string& path)
{
	std::ifstream in(path);
	if (!in) return {};
	std::string line;
	// The head of the file only: a title past the first screen of text is
	// not the document's name, and a monster file must not cost its size
	// to list.
	for (int i = 0; i < 40 && std::getline(in, line); ++i) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.rfind("# ", 0) == 0) {
			std::string title = line.substr(2);
			const size_t a = title.find_first_not_of(" \t");
			if (a == std::string::npos) return {};
			const size_t b = title.find_last_not_of(" \t");
			return title.substr(a, b - a + 1);
		}
		// A fenced block at the top (frontmatter-ish) is skipped wholesale
		// so a "# comment" inside it is not taken for a heading.
		if (line.rfind("```", 0) == 0) {
			while (std::getline(in, line)
			       && line.rfind("```", 0) != 0) {}
		}
	}
	return {};
}


std::vector<Doc> Catalog(const std::string& projectRoot)
{
	std::vector<Doc> out;
	if (projectRoot.empty()) return out;
	std::string root = projectRoot;
	while (root.size() > 1 && root.back() == '/') root.pop_back();

	ScanDir(root, "", out);
	ScanDir(root + "/docs", "docs/", out);

	std::stable_sort(out.begin(), out.end(),
		[](const Doc& a, const Doc& b) {
			const int ra = RankOf(a.leaf), rb = RankOf(b.leaf);
			if (ra != rb) return ra < rb;
			return a.leaf < b.leaf;
		});
	// One ROADMAP is the roadmap; a root one outranks (sorts before) a
	// docs/ copy by the alphabetical tie-break above, and the duplicate
	// is kept listed — hiding a real file would be the catalog editing
	// the project.
	return out;
}

} // namespace docs
