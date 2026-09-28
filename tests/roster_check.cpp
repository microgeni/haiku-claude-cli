// roster_check — print the team the Ask/Assign roster would list for a
// project, from the real session store (session::List()).
//
//   roster_check old <projectDir>   the pre-fix predicate, verbatim:
//                                   exact string, empty project = wildcard
//   roster_check new <projectDir>   paths::SameProject, what the roster,
//                                   tree, board and name check now call
//
// Live sessions are not in the store's view; this checks the on-disk half,
// which is the half that decided the 2026-09-29 wrong roster.
#include <cstdio>
#include <cstring>
#include <string>

#include "paths.h"
#include "session_store.h"

int main(int argc, char** argv)
{
	if (argc != 3 || (strcmp(argv[1], "old") != 0 && strcmp(argv[1], "new") != 0)) {
		fprintf(stderr, "usage: %s old|new <projectDir>\n", argv[0]);
		return 2;
	}
	const bool old = strcmp(argv[1], "old") == 0;
	const std::string projectDir = argv[2];
	int n = 0;
	for (const session::SessionInfo& s : session::List()) {
		if (s.person.empty()) continue;
		if (old) {
			if (!projectDir.empty() && !s.project.empty() && s.project != projectDir)
				continue;
		} else if (!paths::SameProject(s.project, projectDir)) {
			continue;
		}
		printf("%s (%s)\n", s.person.c_str(), s.role.c_str());
		++n;
	}
	printf("-- %d people\n", n);
	return 0;
}
