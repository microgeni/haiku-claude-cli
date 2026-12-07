#include "dir_watch.h"

#include <Directory.h>
#include <Entry.h>

namespace watch {

namespace {

// Ceiling on individually-watched files per directory. The node monitor is
// a finite per-application resource, and a directory that unexpectedly
// holds thousands of files (a project root pointed somewhere odd, say)
// must degrade to "directory-level watching only" rather than starving
// every other watch in the app. Roles and board tasks are far below this.
constexpr size_t kMaxFilesPerDir = 256;

} // namespace


Watcher::Watcher(const BMessenger& target)
	:
	fTarget(target)
{
}


Watcher::~Watcher()
{
	Clear();
}


void
Watcher::Clear()
{
	for (const node_ref& nref : fNodes)
		watch_node(&nref, B_STOP_WATCHING, fTarget);
	fNodes.clear();
}


void
Watcher::Watch(const std::vector<std::string>& dirsOnly,
                const std::vector<std::string>& dirsWithFiles)
{
	// Wholesale replacement rather than a diff: the watched set is small
	// and rebuilt only when the tree is, so the bookkeeping a diff would
	// need costs more than the handful of syscalls it saves.
	Clear();

	auto watchDir = [this](const std::string& path, bool includeFiles) {
		if (path.empty()) return;

		BDirectory dir(path.c_str());
		if (dir.InitCheck() != B_OK) return;   // not created yet; fine

		node_ref dirRef;
		if (dir.GetNodeRef(&dirRef) != B_OK) return;
		if (watch_node(&dirRef, B_WATCH_DIRECTORY, fTarget) == B_OK)
			fNodes.push_back(dirRef);

		if (!includeFiles) return;

		// B_WATCH_DIRECTORY reports entries coming and going, but says
		// nothing about a file being rewritten in place — which is
		// exactly what editing a role or restatusing a task looks like.
		size_t watched = 0;
		BEntry entry;
		dir.Rewind();
		while (dir.GetNextEntry(&entry) == B_OK) {
			if (watched >= kMaxFilesPerDir) break;
			if (!entry.IsFile()) continue;

			node_ref fileRef;
			if (entry.GetNodeRef(&fileRef) != B_OK) continue;
			if (watch_node(&fileRef, B_WATCH_STAT | B_WATCH_ATTR, fTarget)
			        == B_OK) {
				fNodes.push_back(fileRef);
				++watched;
			}
		}
	};

	for (const std::string& path : dirsOnly)      watchDir(path, false);
	for (const std::string& path : dirsWithFiles) watchDir(path, true);
}

} // namespace watch
