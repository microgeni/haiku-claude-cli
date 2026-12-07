// build_watch.h — notice when a newer build of the running app is on disk.
//
// The half of docs/DEV_RELOAD_PLAN.md §3 that tells a running GUI "the
// executable you were started from has been replaced", so File ▸ Restart
// can offer to pick it up. It never restarts anything itself: a build
// finishing must not be able to discard a turn in flight.
//
// Measured on Haiku (2026-09-29): the two ways a build normally lands —
// the linker writing build/Claude, and `make install-gui` renaming a
// temp file over apps/Claude — both put a NEW node at the path and leave
// the running one untouched, so a watch on the running file's node sees
// nothing at all. Only the directory reports them (entry removed, then
// created or moved in). A hand `cp` or `touch` is the opposite: the node
// changes, the directory does not. So both are watched.
#ifndef BUILD_WATCH_H
#define BUILD_WATCH_H

#include <Messenger.h>

namespace buildwatch {

// Start watching the running executable's path on a looper of its own.
// When a different build settles there — a different node, or the same
// node with a new modification time, and no further change for a moment
// (a link and its resource stamping arrive as a burst) — posts
// gui::MSG_NEW_BUILD to `target`, once per distinct build. Idempotent.
void Start(const BMessenger& target);

// Stop watching. Safe to call when not started.
void Stop();

}  // namespace buildwatch

#endif  // BUILD_WATCH_H
