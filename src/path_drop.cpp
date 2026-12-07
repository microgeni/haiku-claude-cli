#include "path_drop.h"

#include <sys/stat.h>

namespace path_drop {

namespace {

// Trim ASCII blanks from the front of `s`, in place.
void TrimFront(std::string& s)
{
	std::size_t i = 0;
	while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
	if (i != 0) s = s.substr(i);
}

// Trim blanks and line endings from both ends.
std::string Trim(const std::string& s)
{
	std::size_t a = 0, b = s.size();
	while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t'
	                 || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
	return s.substr(a, b - a);
}

// Whether `line` looks enough like a path to be worth scanning.
bool LooksLikePath(const std::string& line)
{
	std::size_t i = 0;
	while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
	if (i >= line.size()) return false;
	const char c = line[i];
	if (c == '/') return true;
	if (c == '"' || c == '\'')
		return i + 1 < line.size() && line[i + 1] == '/';
	return false;
}

} // namespace

bool IsRegularFile(const std::string& path)
{
	if (path.empty() || path.front() != '/') return false;
	struct stat st;
	return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool SplitLeadingPaths(const std::string& line,
                       std::vector<std::string>& paths,
                       std::string& remainder,
                       const FilePredicate& isFile)
{
	if (!LooksLikePath(line)) return false;

	std::string              rest = line;
	std::vector<std::string> found;

	while (true) {
		TrimFront(rest);
		if (rest.empty()) break;

		// A quoted path ends at its closing quote; nothing to guess.
		if (rest.front() == '"' || rest.front() == '\'') {
			const char       quote = rest.front();
			const std::size_t close = rest.find(quote, 1);
			if (close == std::string::npos) break;
			const std::string cand = rest.substr(1, close - 1);
			if (!isFile(cand)) break;
			found.push_back(cand);
			rest = rest.substr(close + 1);
			continue;
		}

		// Unquoted: the candidate ends at a blank or at end of line.
		// Longest first, so a path with spaces beats an early match.
		std::vector<std::size_t> bounds;
		for (std::size_t i = 0; i < rest.size(); ++i)
			if (rest[i] == ' ' || rest[i] == '\t') bounds.push_back(i);
		bounds.push_back(rest.size());

		bool matched = false;
		for (auto it = bounds.rbegin(); it != bounds.rend(); ++it) {
			const std::string cand = rest.substr(0, *it);
			if (!isFile(cand)) continue;
			found.push_back(cand);
			rest    = rest.substr(*it);
			matched = true;
			break;
		}
		if (!matched) break;
	}

	if (found.empty()) return false;
	paths     = std::move(found);
	remainder = Trim(rest);
	return true;
}

} // namespace path_drop
