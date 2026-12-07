// A task handed to a person leaves a card on the caller's board.
//
// The fault this pins down: StartTask with `person` reserved a registry
// id and ran the work, but posted nothing to .claude/board/. The board
// therefore read "no work" while dozens of tasks were in flight, and the
// WebPositive2 team twice took an empty board at face value (2026-09-29).
//
// Assign posted a card and StartTask did not, so the two halves of
// delegation disagreed about whether work was visible. These tests hold
// the card lifecycle — open on hand-over, closed by collection — and the
// one property the registry cannot get from a global: the card belongs to
// the project whose session made the call, not to whatever window is in
// front.
//
// Links the real board.cpp and subagent.cpp via the CLI object set: the
// lifecycle IS the files and their BFS attributes, so a mock would prove
// nothing that matters.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <Node.h>
#include <TypeConstants.h>

#include "board.h"
#include "subagent.h"

namespace {

// A throwaway project root, unique per test, removed on destruction. The
// board is real files, so each test needs a board nobody else writes to.
class TempProject {
public:
	explicit TempProject(const std::string& tag)
	{
		std::ostringstream path;
		path << "/tmp/claude-board-test-" << getpid() << "-" << tag;
		fRoot = path.str();
		_Remove();
		mkdir(fRoot.c_str(), 0755);
	}

	~TempProject() { _Remove(); }

	TempProject(const TempProject&)            = delete;
	TempProject& operator=(const TempProject&) = delete;

	const std::string& Root() const { return fRoot; }
	std::string BoardDir() const { return board::Dir(fRoot); }

	// Every .task file on this project's board.
	std::vector<std::string> Cards() const
	{
		std::vector<std::string> out;
		DIR* dir = opendir(BoardDir().c_str());
		if (dir == nullptr) return out;
		while (dirent* e = readdir(dir)) {
			const std::string name = e->d_name;
			if (name.size() > 5 && name.compare(name.size() - 5, 5, ".task") == 0)
				out.push_back(BoardDir() + "/" + name);
		}
		closedir(dir);
		return out;
	}

private:
	void _Remove()
	{
		// Depth-first by hand: no <filesystem> in this build, and the tree
		// is known to be at most <root>/.claude/board/{archive/,}*.task.
		const std::string boardDir = board::Dir(fRoot);
		const std::string archive  = boardDir + "/archive";
		DIR* sub = opendir(archive.c_str());
		if (sub != nullptr) {
			while (dirent* e = readdir(sub)) {
				const std::string name = e->d_name;
				if (name == "." || name == "..") continue;
				unlink((archive + "/" + name).c_str());
			}
			closedir(sub);
		}
		rmdir(archive.c_str());
		DIR* dir = opendir(boardDir.c_str());
		if (dir != nullptr) {
			while (dirent* e = readdir(dir)) {
				const std::string name = e->d_name;
				if (name == "." || name == "..") continue;
				unlink((boardDir + "/" + name).c_str());
			}
			closedir(dir);
		}
		rmdir(boardDir.c_str());
		rmdir((fRoot + "/.claude").c_str());
		rmdir(fRoot.c_str());
	}

	std::string fRoot;
};

std::string ReadFile(const std::string& path)
{
	std::ifstream in(path);
	std::ostringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

bool Has(const std::string& text, const std::string& what)
{
	return text.find(what) != std::string::npos;
}

// The separator Assign's cards end with today. Spelled out rather than
// shared with board.cpp on purpose: this is the on-disk format, and a
// test that imported the constant could not notice it changing.
const char* const kDoneSep = "---- done ----";

}  // namespace


// ── 1. The card exists while the task runs ─────────────────────────────

TEST_CASE("handing a task to a person opens exactly one card, before it finishes")
{
	TempProject project("open");
	std::string error;

	const std::string id = subagent::BeginOnBoard("Maja: rerun T98",
		project.Root(), "Rerun T98 on the bench and report.", "Maja",
		"Olof", &error);
	REQUIRE_FALSE(id.empty());

	// Exactly one card, and it is there NOW — not after collection.
	const std::vector<std::string> cards = project.Cards();
	REQUIRE(cards.size() == 1);

	// The registry knows which card is its own.
	CHECK(subagent::Get(id).card == cards.front());

	board::Task card;
	REQUIRE(board::Read(cards.front(), card));
	CHECK(card.status == board::Status::Doing);     // in progress, not To do
	CHECK(card.assignee == "Maja");
	CHECK(card.from == "Olof");
	CHECK(Has(card.request, "Rerun T98"));

	// Nothing claims it is finished yet.
	CHECK_FALSE(Has(ReadFile(cards.front()), kDoneSep));
	CHECK(subagent::Get(id).state == subagent::State::Running);
}


// ── 2. Collection closes the card ──────────────────────────────────────

TEST_CASE("collecting a finished task appends the done separator and the reply")
{
	TempProject project("done");
	std::string error;

	const std::string id = subagent::BeginOnBoard("Maja: rerun T98",
		project.Root(), "Rerun T98.", "Maja", "Olof", &error);
	REQUIRE_FALSE(id.empty());
	const std::string card = subagent::Get(id).card;
	REQUIRE_FALSE(card.empty());

	subagent::Complete(id, true, "Maja replies:\n\nRan it. 9/7 green.");

	const std::string body = ReadFile(card);
	CHECK(Has(body, "Rerun T98."));            // the request is kept
	CHECK(Has(body, kDoneSep));
	CHECK(Has(body, "9/7 green."));
	// The reply goes after the separator, not before it.
	CHECK(body.find(kDoneSep) < body.find("9/7 green."));

	board::Task closed;
	REQUIRE(board::Read(card, closed));
	CHECK(closed.status == board::Status::Done);
	CHECK(Has(closed.result, "9/7 green."));
	CHECK(closed.completed > 0);
}


// ── 3. A failure never reads "done" ────────────────────────────────────

TEST_CASE("a failed, refused or killed task is marked failed and never says done")
{
	TempProject project("failed");
	std::string error;

	const std::string id = subagent::BeginOnBoard("Maja: rerun T98",
		project.Root(), "Rerun T98.", "Maja", "Olof", &error);
	REQUIRE_FALSE(id.empty());
	const std::string card = subagent::Get(id).card;
	REQUIRE_FALSE(card.empty());

	subagent::Complete(id, false, "error: Maja: the turn was cancelled");

	const std::string body = ReadFile(card);
	// The whole point: a reader skimming for the separator must not find
	// one on work that did not happen.
	CHECK_FALSE(Has(body, kDoneSep));
	CHECK(Has(body, "---- failed ----"));
	CHECK(Has(body, "cancelled"));

	board::Task closed;
	REQUIRE(board::Read(card, closed));
	CHECK(closed.status != board::Status::Done);
	CHECK(closed.status == board::Status::Blocked);   // the board's failed state
	CHECK(subagent::Get(id).state == subagent::State::Failed);
}


// ── 4. The calling project's board, not the front window's ─────────────

TEST_CASE("with two projects open each card lands only on the caller's board")
{
	// The registry is process-wide and the GUI has many windows, so the
	// board has to come from the calling session's project. If it were
	// read from the front window, one of these would land in the other's
	// board — the failure the WebPositive2 team would actually hit.
	TempProject one("proj-one");
	TempProject two("proj-two");
	std::string error;

	const std::string idOne = subagent::BeginOnBoard("Maja: task one",
		one.Root(), "Work for project one.", "Maja", "Olof", &error);
	const std::string idTwo = subagent::BeginOnBoard("Ida: task two",
		two.Root(), "Work for project two.", "Ida", "Vera", &error);
	REQUIRE_FALSE(idOne.empty());
	REQUIRE_FALSE(idTwo.empty());

	REQUIRE(one.Cards().size() == 1);
	REQUIRE(two.Cards().size() == 1);
	CHECK(subagent::Get(idOne).card == one.Cards().front());
	CHECK(subagent::Get(idTwo).card == two.Cards().front());

	// Each card carries its own project's work, with no bleed either way.
	CHECK(Has(ReadFile(one.Cards().front()), "project one"));
	CHECK_FALSE(Has(ReadFile(one.Cards().front()), "project two"));
	CHECK(Has(ReadFile(two.Cards().front()), "project two"));
	CHECK_FALSE(Has(ReadFile(two.Cards().front()), "project one"));

	// Closing one leaves the other alone and still running.
	subagent::Complete(idOne, true, "one done");
	CHECK(Has(ReadFile(one.Cards().front()), kDoneSep));
	CHECK_FALSE(Has(ReadFile(two.Cards().front()), kDoneSep));
	CHECK(one.Cards().size() == 1);
	CHECK(two.Cards().size() == 1);
}


// ── 5. Assign is unchanged ─────────────────────────────────────────────

TEST_CASE("Assign still posts a card that waits for the user to start it")
{
	// Assign's contract: the card is To do and nothing runs. StartTask
	// gained an initial status; the default must not have moved under it.
	TempProject project("assign");

	const std::string path = board::Post(project.Root(),
		"Check the bench inventory.", "Signe", "Olof");
	REQUIRE_FALSE(path.empty());

	board::Task card;
	REQUIRE(board::Read(path, card));
	CHECK(card.status == board::Status::Todo);   // NOT Doing
	CHECK(card.assignee == "Signe");
	CHECK(card.from == "Olof");
	CHECK(card.result.empty());
	CHECK(card.completed == 0);
	CHECK_FALSE(Has(ReadFile(path), kDoneSep));
	CHECK(project.Cards().size() == 1);
}

TEST_CASE("a task with no project has no board, and runs anyway")
{
	// A window with no project directory must still be able to hand work
	// over: a missing board is not a reason to refuse the work.
	std::string error;
	const std::string id = subagent::BeginOnBoard("Maja: no project",
		"", "Do it.", "Maja", "Olof", &error);
	REQUIRE_FALSE(id.empty());
	CHECK(subagent::Get(id).card.empty());

	subagent::Complete(id, true, "done anyway");
	CHECK(subagent::Get(id).state == subagent::State::Done);
	CHECK(subagent::Get(id).result == "done anyway");
}


// ── Clearing old activity archives, and only what is safe ──────────────
//
// The feed's "Clear old…" button rests on two promises made in board.h:
// only FINISHED, DATED cards are offered, and archiving moves them —
// attributes intact, still on disk — rather than deleting anything.

namespace {

// Backdate a card's closing time. The attribute name is the on-disk
// format, spelled out for the same reason kDoneSep is.
void BackdateCompleted(const std::string& path, time_t when)
{
	BNode node(path.c_str());
	REQUIRE(node.InitCheck() == B_OK);
	const int64 v = static_cast<int64>(when);
	REQUIRE(node.WriteAttr("claude:completed", B_INT64_TYPE, 0, &v,
	                       sizeof(v)) == (ssize_t)sizeof(v));
}

}  // namespace

TEST_CASE("only finished, dated cards are offered for archiving")
{
	TempProject project("archive-pick");
	const time_t now = time(nullptr);

	// An old finished card, a fresh finished card, an old OPEN card, and
	// an old finished card with no usable date.
	const std::string oldDone =
		board::Post(project.Root(), "old done", "a", "");
	board::SetDone(oldDone, "done long ago");
	BackdateCompleted(oldDone, now - 8 * 24 * 60 * 60);

	const std::string freshDone =
		board::Post(project.Root(), "fresh done", "a", "");
	board::SetDone(freshDone, "done just now");

	const std::string oldOpen =
		board::Post(project.Root(), "old open", "a", "");

	const std::string undated =
		board::Post(project.Root(), "undated done", "a", "");
	board::SetDone(undated, "done, date unknown");
	{
		BNode node(undated.c_str());
		REQUIRE(node.InitCheck() == B_OK);
		node.RemoveAttr("claude:completed");
		node.RemoveAttr("claude:modified");
	}

	const std::vector<std::string> old =
		board::ArchivableBefore(project.Root(), now - 7 * 24 * 60 * 60);
	REQUIRE(old.size() == 1);
	// Compared by leaf: /tmp is a symlink on Haiku, and List() hands back
	// the resolved path while Post() returned the symlinked one.
	CHECK(old[0].substr(old[0].rfind('/'))
	      == oldDone.substr(oldDone.rfind('/')));
}

TEST_CASE("archiving moves the card out of the board, not off the disk")
{
	TempProject project("archive-move");
	const time_t now = time(nullptr);

	const std::string card =
		board::Post(project.Root(), "finished work", "a", "");
	board::SetDone(card, "all done");
	BackdateCompleted(card, now - 8 * 24 * 60 * 60);
	REQUIRE(board::List(project.Root()).size() == 1);

	const std::vector<std::string> old =
		board::ArchivableBefore(project.Root(), now - 7 * 24 * 60 * 60);
	CHECK(board::Archive(project.Root(), old) == 1);

	// Gone from every view…
	CHECK(board::List(project.Root()).empty());

	// …but alive in the archive, body and attributes intact.
	const size_t slash = card.rfind('/');
	const std::string moved = project.BoardDir() + "/archive"
	                        + card.substr(slash);
	CHECK(access(moved.c_str(), F_OK) == 0);
	CHECK(Has(ReadFile(moved), "finished work"));
	CHECK(Has(ReadFile(moved), "all done"));
	{
		BNode node(moved.c_str());
		REQUIRE(node.InitCheck() == B_OK);
		char status[16] = {};
		REQUIRE(node.ReadAttr("claude:status", B_STRING_TYPE, 0, status,
		                      sizeof(status) - 1) > 0);
		CHECK(std::string(status) == "done");
	}

	// A second card with the same title archives beside the first, never
	// over it.
	const std::string again =
		board::Post(project.Root(), "finished work", "a", "");
	board::SetDone(again, "done again");
	BackdateCompleted(again, now - 9 * 24 * 60 * 60);
	CHECK(board::Archive(project.Root(),
		board::ArchivableBefore(project.Root(),
		                        now - 7 * 24 * 60 * 60)) == 1);
	CHECK(Has(ReadFile(moved), "all done"));   // the first is untouched
}


// ── Orphan sweep — Doing cards the app died under ───────────────────────

TEST_CASE("the sweep fails orphaned Doing cards and touches nothing else")
{
	TempProject project("sweep");

	// An orphan: Doing, carrying a task id nobody recognises.
	const std::string orphan =
		board::Post(project.Root(), "died mid-run", "a", "");
	board::SetStatus(orphan, board::Status::Doing);
	{
		BNode node(orphan.c_str());
		REQUIRE(node.InitCheck() == B_OK);
		const char* id = "task-99";
		node.WriteAttr("claude:task_id", B_STRING_TYPE, 0, id, strlen(id) + 1);
	}
	// Assign's card: Doing by hand, NO task id — the user drives it.
	const std::string assigned =
		board::Post(project.Root(), "user driven", "a", "");
	board::SetStatus(assigned, board::Status::Doing);
	// A genuinely live card.
	const std::string livePath =
		board::Post(project.Root(), "still running", "a", "");
	board::SetStatus(livePath, board::Status::Doing);
	{
		BNode node(livePath.c_str());
		const char* id = "task-7";
		node.WriteAttr("claude:task_id", B_STRING_TYPE, 0, id, strlen(id) + 1);
	}

	const int swept = board::SweepOrphans(project.Root(),
		[](const std::string& id) { return id == "task-7"; });
	CHECK(swept == 1);

	board::Task t;
	REQUIRE(board::Read(orphan, t));
	CHECK(t.status == board::Status::Blocked);     // SetFailed's state
	CHECK(Has(t.result.empty() ? ReadFile(orphan) : t.result,
	          "interrupted"));
	REQUIRE(board::Read(assigned, t));
	CHECK(t.status == board::Status::Doing);       // untouched
	REQUIRE(board::Read(livePath, t));
	CHECK(t.status == board::Status::Doing);       // untouched

	// Idempotent: the same sweep again finds nothing new — the orphan is
	// already failed and the live card is still live.
	CHECK(board::SweepOrphans(project.Root(),
		[](const std::string& id) { return id == "task-7"; }) == 0);
}
