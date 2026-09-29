// build_watch.cpp — see build_watch.h.
#include "build_watch.h"

#include "gui_messages.h"

#include <Looper.h>
#include <MessageRunner.h>
#include <Node.h>
#include <NodeMonitor.h>
#include <image.h>

#include <memory>
#include <string>
#include <sys/stat.h>

namespace buildwatch {

namespace {

constexpr uint32 kMsgSettle = 'bwSt';
// Quiet period before a change counts. A GUI link is followed at once by
// xres and addattr rewriting the new file; announcing mid-burst would
// offer a restart into a binary that is not finished.
constexpr bigtime_t kSettleDelay = 1500000;   // 1.5 s

// Identity of the file currently at the path: node plus mtime. A new
// build changes the node (link, install-gui) or the mtime (cp, touch).
struct Stamp {
	dev_t  dev   = -1;
	ino_t  ino   = -1;
	time_t mtime = 0;
	bool operator==(const Stamp& o) const
		{ return dev == o.dev && ino == o.ino && mtime == o.mtime; }
	bool operator!=(const Stamp& o) const { return !(*this == o); }
};

bool StampOf(const std::string& path, Stamp& out)
{
	struct stat st;
	if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0)
		return false;
	out.dev = st.st_dev;
	out.ino = st.st_ino;
	out.mtime = st.st_mtime;
	return true;
}

class Watcher : public BLooper {
public:
	Watcher(const std::string& path, const BMessenger& target)
		:
		BLooper("build watcher", B_LOW_PRIORITY),
		fPath(path),
		fLeaf(path.substr(path.rfind('/') + 1)),
		fTarget(target)
	{
		StampOf(fPath, fRunning);
		fAnnounced = fRunning;
	}

	// Arm the watches. Must run once the looper is running (the
	// messenger needs it).
	void Arm()
	{
		stop_watching(BMessenger(this));
		BNode dir(fPath.substr(0, fPath.rfind('/')).c_str());
		node_ref ref;
		if (dir.GetNodeRef(&ref) == B_OK)
			watch_node(&ref, B_WATCH_DIRECTORY, BMessenger(this));
		// The node currently at the path: it is replaced by every link,
		// so this is re-armed after each settle.
		BNode file(fPath.c_str());
		if (file.GetNodeRef(&ref) == B_OK)
			watch_node(&ref, B_WATCH_STAT, BMessenger(this));
	}

	void MessageReceived(BMessage* msg) override
	{
		switch (msg->what) {
		case B_NODE_MONITOR: {
			// Directory events arrive for every entry in it; only ours
			// matter. Stat events come from the watched node itself and
			// carry no name.
			int32 op = 0;
			msg->FindInt32("opcode", &op);
			if (op != B_STAT_CHANGED) {
				const char* name = nullptr;
				if (msg->FindString("name", &name) != B_OK || name == nullptr
				    || fLeaf != name)
					return;
			}
			// (Re)start the quiet period.
			BMessage settle(kMsgSettle);
			fSettle = std::make_unique<BMessageRunner>(BMessenger(this),
			    &settle, kSettleDelay, 1);
			break;
		}
		case kMsgSettle: {
			fSettle.reset();
			Arm();   // follow the new node, whatever happened
			Stamp now;
			// Missing (mid-link, or deleted): nothing to offer yet. The
			// entry reappearing will start another quiet period.
			if (!StampOf(fPath, now)) break;
			if (now == fRunning || now == fAnnounced) break;
			fAnnounced = now;
			BMessage note(gui::MSG_NEW_BUILD);
			note.AddString("path", fPath.c_str());
			fTarget.SendMessage(&note);
			break;
		}
		default:
			BLooper::MessageReceived(msg);
		}
	}

	bool QuitRequested() override
	{
		stop_watching(BMessenger(this));
		fSettle.reset();
		return true;
	}

private:
	const std::string fPath;
	const std::string fLeaf;
	const BMessenger  fTarget;
	Stamp             fRunning;     // the build this process was started from
	Stamp             fAnnounced;   // the last build a notice was sent for
	std::unique_ptr<BMessageRunner> fSettle;
};

Watcher* gWatcher = nullptr;   // app thread only (Start/Stop)

}  // namespace


void Start(const BMessenger& target)
{
	if (gWatcher != nullptr) return;
	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (info.type != B_APP_IMAGE) continue;
		gWatcher = new Watcher(info.name, target);
		gWatcher->Run();
		if (gWatcher->Lock()) {
			gWatcher->Arm();
			gWatcher->Unlock();
		}
		return;
	}
}


void Stop()
{
	if (gWatcher == nullptr) return;
	// BLooper::Quit deletes the looper.
	if (gWatcher->Lock()) gWatcher->Quit();
	gWatcher = nullptr;
}

}  // namespace buildwatch
