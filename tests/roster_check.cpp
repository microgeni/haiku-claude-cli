// roster_check — print the team the Ask/Assign roster would list for a
// project, from the real session store (session::List()).
//
//   roster_check old <projectDir>   the pre-fix predicate, verbatim:
//                                   exact string, empty project = wildcard
//   roster_check new <projectDir>   paths::SameProject (80e4ebb): every
//                                   session filed under the project
//   roster_check team <projectDir>  team::Load — <project>/.claude/team,
//                                   the only source since the 2026-09-29
//                                   "project settings folder" directive;
//                                   also says whether each session exists
//
// Live sessions are not in the store's view; this checks the on-disk half,
// which is the half that decided the 2026-09-29 wrong roster.
#include <cstdio>
#include <cstring>
#include <string>

#include "paths.h"
#include "session_store.h"
#include "team.h"
#include <unistd.h>

int main(int argc, char** argv)
{
	if (argc != 3 || (strcmp(argv[1], "old") != 0 && strcmp(argv[1], "new") != 0
	                  && strcmp(argv[1], "team") != 0)) {
		fprintf(stderr, "usage: %s old|new|team <projectDir>\n", argv[0]);
		return 2;
	}
	if (strcmp(argv[1], "team") == 0) {
		int n = 0;
		for (const team::Member& m : team::Load(argv[2])) {
			const std::string path = team::SessionPath(m);
			printf("%s (%s)%s\n", m.name.c_str(), m.role.c_str(),
			       path.empty() ? "  [no session named]"
			       : access(path.c_str(), F_OK) != 0 ? "  [session file missing]" : "");
			++n;
		}
		printf("-- %d people\n", n);
		return 0;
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
