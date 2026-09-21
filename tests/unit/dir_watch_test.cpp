// Unit tests for watch::Watcher (node monitoring).
//
// These exercise the real kernel node monitor against real files in a
// temporary directory, because the whole point of the class is the
// syscall: a mocked version would prove nothing about whether the flags
// are right, and the flags are the only thing that is easy to get wrong.
//
// A BLooper stands in for the ChatWindow. Node monitor messages are
// delivered to any valid BMessenger port, so no BApplication is needed.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include <Looper.h>
#include <Message.h>
#include <NodeMonitor.h>

#include "dir_watch.h"

namespace {

// Counts B_NODE_MONITOR messages. Runs on its own looper thread, so the
// counter is atomic.
class CountingLooper : public BLooper {
public:
	CountingLooper() : BLooper("watch-test") {}

	void MessageReceived(BMessage* msg) override
	{
		if (msg->what == B_NODE_MONITOR) fCount.fetch_add(1);
		BLooper::MessageReceived(msg);
	}

	int Count() const { return fCount.load(); }
	void Reset()      { fCount.store(0); }

	// Wait until at least one message has arrived, or the timeout lapses.
	bool WaitForEvent(int ms = 2000)
	{
		for (int i = 0; i < ms; ++i) {
			if (fCount.load() > 0) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return false;
	}

private:
	std::atomic<int> fCount { 0 };
};

// A temporary directory that cleans itself up.
struct TempDir {
	std::string path;

	TempDir()
	{
		char tmpl[] = "/tmp/claude-watch-XXXXXX";
		const char* made = mkdtemp(tmpl);
		path = made ? made : "";
	}

	~TempDir()
	{
		if (!path.empty())
			std::system(("rm -rf '" + path + "' 2>/dev/null").c_str());
	}

	std::string File(const std::string& name) const
	{
		return path + "/" + name;
	}

	void Write(const std::string& name, const std::string& body) const
	{
		std::ofstream f(File(name));
		f << body;
	}
};

} // namespace


TEST_CASE("a new file in a watched directory reports an event")
{
	TempDir dir;
	REQUIRE_FALSE(dir.path.empty());

	CountingLooper* looper = new CountingLooper();
	looper->Run();

	{
		watch::Watcher watcher{ BMessenger(nullptr, looper) };
		watcher.Watch({ dir.path }, {});
		CHECK(watcher.CountWatched() == 1);   // the directory itself

		dir.Write("fresh.md", "hello");
		CHECK(looper->WaitForEvent());
	}

	looper->Lock();
	looper->Quit();
}


TEST_CASE("rewriting an existing file reports an event only with file watches")
{
	// The distinction that matters for roles: editing a prompt in place
	// leaves the directory listing identical, so B_WATCH_DIRECTORY alone
	// sees nothing. This is why the role and board directories are watched
	// per file while the session store is not.
	TempDir dir;
	REQUIRE_FALSE(dir.path.empty());
	dir.Write("role.md", "original");

	CountingLooper* looper = new CountingLooper();
	looper->Run();

	SUBCASE("directory-level watching does not see an in-place rewrite")
	{
		watch::Watcher watcher{ BMessenger(nullptr, looper) };
		watcher.Watch({ dir.path }, {});
		looper->Reset();

		dir.Write("role.md", "edited in place");
		// Deliberately a short wait: we are asserting silence.
		CHECK_FALSE(looper->WaitForEvent(300));
	}

	SUBCASE("file-level watching does see it")
	{
		watch::Watcher watcher{ BMessenger(nullptr, looper) };
		watcher.Watch({}, { dir.path });
		// The directory plus the one file inside it.
		CHECK(watcher.CountWatched() == 2);
		looper->Reset();

		dir.Write("role.md", "edited in place");
		CHECK(looper->WaitForEvent());
	}

	looper->Lock();
	looper->Quit();
}


TEST_CASE("Watch replaces the previous set rather than adding to it")
{
	// Watch() clears first, which is what lets ChatWindow re-arm on every
	// tree rebuild without leaking watches.
	TempDir a, b;
	REQUIRE_FALSE(a.path.empty());
	REQUIRE_FALSE(b.path.empty());

	CountingLooper* looper = new CountingLooper();
	looper->Run();

	{
		watch::Watcher watcher{ BMessenger(nullptr, looper) };
		watcher.Watch({ a.path }, {});
		CHECK(watcher.CountWatched() == 1);

		watcher.Watch({ b.path }, {});
		CHECK(watcher.CountWatched() == 1);   // not 2

		// The first directory is no longer watched.
		looper->Reset();
		a.Write("ignored.md", "x");
		CHECK_FALSE(looper->WaitForEvent(300));

		// The second one is.
		looper->Reset();
		b.Write("noticed.md", "x");
		CHECK(looper->WaitForEvent());
	}

	looper->Lock();
	looper->Quit();
}


TEST_CASE("Clear stops every watch")
{
	TempDir dir;
	REQUIRE_FALSE(dir.path.empty());

	CountingLooper* looper = new CountingLooper();
	looper->Run();

	{
		watch::Watcher watcher{ BMessenger(nullptr, looper) };
		watcher.Watch({ dir.path }, {});
		watcher.Clear();
		CHECK(watcher.CountWatched() == 0);

		looper->Reset();
		dir.Write("after-clear.md", "x");
		CHECK_FALSE(looper->WaitForEvent(300));
	}

	looper->Lock();
	looper->Quit();
}


TEST_CASE("a missing directory is skipped, not fatal")
{
	// The project's .claude/agents and .claude/board often do not exist
	// yet; watching must degrade quietly rather than refusing.
	CountingLooper* looper = new CountingLooper();
	looper->Run();

	{
		watch::Watcher watcher{ BMessenger(nullptr, looper) };
		watcher.Watch({ "/tmp/claude-does-not-exist-12345" },
		              { "/tmp/also-missing-67890" });
		CHECK(watcher.CountWatched() == 0);
	}

	looper->Lock();
	looper->Quit();
}
