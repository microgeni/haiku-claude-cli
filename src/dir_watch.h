#ifndef HAIKU_CLAUDE_CLI_DIR_WATCH_H
#define HAIKU_CLAUDE_CLI_DIR_WATCH_H

#include <string>
#include <vector>

#include <Messenger.h>
#include <Node.h>
#include <NodeMonitor.h>

// Live filesystem watching for the project tree.
//
// The tree is built from four places — the session store, the user role
// library, the project's .claude/agents, and .claude/board — and until now
// it only ever refreshed when the GUI itself changed something. A role
// edited in an editor, a session written by the CLI, or a board task
// touched by another window stayed invisible until something unrelated
// triggered a rebuild.
//
// This is a thin RAII wrapper over watch_node(): it holds a set of watched
// nodes and stops watching them on destruction or on the next Watch()
// call. It deliberately does no interpretation — every change arrives at
// the target as a plain B_NODE_MONITOR message, and the owner decides what
// to do (ChatWindow debounces, then rebuilds once).
namespace watch {

class Watcher {
public:
	explicit Watcher(const BMessenger& target);
	~Watcher();

	Watcher(const Watcher&)            = delete;
	Watcher& operator=(const Watcher&) = delete;

	// Replace the entire watched set.
	//
	// `dirsOnly` are watched with B_WATCH_DIRECTORY, which reports entries
	// appearing, disappearing and being renamed — enough for "a
	// conversation was created or deleted", and the right choice for a
	// directory that may hold thousands of files.
	//
	// `dirsWithFiles` get that plus B_WATCH_STAT | B_WATCH_ATTR on each
	// file directly inside them, which is what catches a role's prompt
	// being rewritten in place or a board task's claude:status attribute
	// changing — neither of which alters the directory listing. Use it
	// only where the file count is known to be small.
	//
	// Both lists are applied in one call because each call replaces
	// everything: two calls would leave only the second one's watches.
	void Watch(const std::vector<std::string>& dirsOnly,
	           const std::vector<std::string>& dirsWithFiles);

	// Stop watching everything. Called by the destructor.
	void Clear();

	// How many nodes are currently watched. For diagnostics and tests.
	size_t CountWatched() const { return fNodes.size(); }

private:
	BMessenger            fTarget;
	std::vector<node_ref> fNodes;
};

} // namespace watch

#endif // HAIKU_CLAUDE_CLI_DIR_WATCH_H
