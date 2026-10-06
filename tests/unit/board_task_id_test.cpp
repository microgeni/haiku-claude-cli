// A handed-over task's board card carries the task's id.
//
// The fault this pins down: StartTask with `person` opens a card and
// returns an id such as task-1, but the card did not say which task it
// was. A card and its TaskStatus entry could only be matched by assignee
// and time, which fails exactly when the same person gets two tasks close
// together. Worse, ids restarted at 1 in every process, so two sessions
// (or one restart) could each put a "task-1" card on the same board.
//
// These tests hold three things:
//   - the card names its task, as a BFS attribute AND as a visible body
//     line, from the moment it exists and not only once it finishes;
//   - the id works from both directions: TaskStatus names the card's path,
//     and the card's id is the one StartTask returned;
//   - the id is unique across the board, not merely within one process —
//     proven with real separate processes, not a simulated reset.
//
// Like board_handover_test this links the real board.cpp and subagent.cpp:
// the contract IS files and BFS attributes. The attribute and the body
// line are read here with the raw Haiku API and spelled out literally, so
// a rename in board.cpp cannot go unnoticed by sharing its constant.
//
// Own main(): one test re-runs this very binary (see --post-card) so the
// "restart" is a genuine fresh process whose counters start from scratch.
#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Node.h>
#include <fs_attr.h>

#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "board.h"
#include "subagent.h"
#include "tools.h"

namespace {

// Path of this test binary, so a test can run it again as a child.
std::string gSelf;

class TempProject {
public:
	explicit TempProject(const std::string& tag)
	{
		std::ostringstream path;
		path << "/tmp/claude-taskid-test-" << getpid() << "-" << tag;
		fRoot = path.str();
		_Remove();
		mkdir(fRoot.c_str(), 0755);
	}

	~TempProject() { _Remove(); }

	TempProject(const TempProject&)            = delete;
	TempProject& operator=(const TempProject&) = delete;

	const std::string& Root() const { return fRoot; }

	std::vector<std::string> Cards() const
	{
		std::vector<std::string> out;
		const std::string boardDir = board::Dir(fRoot);
		DIR* dir = opendir(boardDir.c_str());
		if (dir == nullptr) return out;
		while (dirent* e = readdir(dir)) {
			const std::string name = e->d_name;
			if (name.size() > 5 && name.compare(name.size() - 5, 5, ".task") == 0)
				out.push_back(boardDir + "/" + name);
		}
		closedir(dir);
		return out;
	}

private:
	void _Remove()
	{
		const std::string boardDir = board::Dir(fRoot);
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

// A string attribute, "" when absent.
std::string AttrOf(const std::string& path, const char* name)
{
	BNode node(path.c_str());
	if (node.InitCheck() != B_OK) return {};
	attr_info info;
	if (node.GetAttrInfo(name, &info) != B_OK || info.size <= 0) return {};
	std::string v(static_cast<size_t>(info.size), '\0');
	node.ReadAttr(name, info.type, 0, &v[0], static_cast<size_t>(info.size));
	while (!v.empty() && v.back() == '\0') v.pop_back();
	return v;
}

// The `Task: <id>` lines in a card body, ids only. A card should have
// exactly one.
std::vector<std::string> TaskLines(const std::string& body)
{
	std::vector<std::string> out;
	std::istringstream in(body);
	std::string line;
	while (std::getline(in, line)) {
		if (line.compare(0, 6, "Task: ") == 0) out.push_back(line.substr(6));
	}
	return out;
}

// The trailing counter of an id: "task-7" -> "task-7", and a longer form
// such as "task-ab12cd34-7" -> "task-7", the short id older callers use.
std::string ShortIdOf(const std::string& id)
{
	const size_t dash = id.rfind('-');
	if (dash == std::string::npos) return id;
	return "task-" + id.substr(dash + 1);
}

std::string TaskStatusText(const std::string& id)
{
	nlohmann::json in = nlohmann::json::object();
	in["id"] = id;
	return tools::Run("TaskStatus", in).content;
}

// Run this binary again as a fresh process that opens one person-task and
// leaves it running. Returns its stdout, "id=<returned id>\ncard=<path>\n".
std::string RunChild(const std::string& root, const std::string& person)
{
	const std::string cmd = "'" + gSelf + "' --post-card '" + root + "' '"
	                      + person + "'";
	std::string out;
	if (FILE* p = popen(cmd.c_str(), "r")) {
		char buf[512];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
		pclose(p);
	}
	return out;
}

std::string Field(const std::string& text, const std::string& key)
{
	const std::string tag = key + "=";
	const size_t at = text.find(tag);
	if (at == std::string::npos) return {};
	const size_t end = text.find('\n', at);
	return text.substr(at + tag.size(),
	                   end == std::string::npos ? std::string::npos
	                                            : end - at - tag.size());
}

}  // namespace


// ── 1. The card names its task, while the task runs ────────────────────

TEST_CASE("a person-task's card carries its task id as attribute and body line, while running")
{
	TempProject project("carry");
	std::string error;

	const std::string id = subagent::BeginOnBoard("Maja: rerun T98",
		project.Root(), "Rerun T98 on the bench.", "Maja", "Olof", &error);
	REQUIRE_FALSE(id.empty());
	REQUIRE(project.Cards().size() == 1);
	const std::string card = project.Cards().front();

	// Still running: nothing has been collected or completed.
	REQUIRE(subagent::Get(id).state == subagent::State::Running);

	// The BFS attribute, next to claude:assignee and friends.
	CHECK(AttrOf(card, "claude:assignee") == "Maja");
	CHECK(AttrOf(card, "claude:task_id") == id);

	// The visible line, so the id shows in the board view and survives a
	// copy to a filesystem without attributes. Exactly one, and equal to
	// what StartTask returned.
	const std::vector<std::string> lines = TaskLines(ReadFile(card));
	REQUIRE(lines.size() == 1);
	CHECK(lines.front() == id);

	// The request is still in the body, and still the card's title.
	CHECK(Has(ReadFile(card), "Rerun T98 on the bench."));
	board::Task t;
	REQUIRE(board::Read(card, t));
	CHECK(t.status == board::Status::Doing);
	CHECK(Has(t.request, "Rerun T98"));
}

TEST_CASE("the task id survives the card being closed, done or failed")
{
	TempProject project("close");
	std::string error;

	const std::string a = subagent::BeginOnBoard("Maja: a", project.Root(),
		"Work A.", "Maja", "Olof", &error);
	const std::string b = subagent::BeginOnBoard("Ida: b", project.Root(),
		"Work B.", "Ida", "Olof", &error);
	REQUIRE_FALSE(a.empty());
	REQUIRE_FALSE(b.empty());
	const std::string cardA = subagent::Get(a).card;
	const std::string cardB = subagent::Get(b).card;
	REQUIRE_FALSE(cardA.empty());
	REQUIRE_FALSE(cardB.empty());

	subagent::Complete(a, true,  "A finished.");
	subagent::Complete(b, false, "error: B was cancelled");

	CHECK(AttrOf(cardA, "claude:task_id") == a);
	CHECK(AttrOf(cardB, "claude:task_id") == b);
	REQUIRE(TaskLines(ReadFile(cardA)).size() == 1);
	REQUIRE(TaskLines(ReadFile(cardB)).size() == 1);
	CHECK(TaskLines(ReadFile(cardA)).front() == a);
	CHECK(TaskLines(ReadFile(cardB)).front() == b);
	// Closing still reads back as before: the line is part of the request,
	// the reply is after the separator, and failure is still not "done".
	CHECK(Has(ReadFile(cardA), "---- done ----"));
	CHECK(Has(ReadFile(cardB), "---- failed ----"));
	CHECK_FALSE(Has(ReadFile(cardB), "---- done ----"));
}


// ── 2. Both directions: card -> id, id -> card ─────────────────────────

TEST_CASE("TaskStatus for a person-task reports its card's path")
{
	TempProject project("status");
	std::string error;

	const std::string id = subagent::BeginOnBoard("Maja: rerun T98",
		project.Root(), "Rerun T98.", "Maja", "Olof", &error);
	REQUIRE_FALSE(id.empty());
	const std::string card = subagent::Get(id).card;
	REQUIRE_FALSE(card.empty());

	// While it runs...
	CHECK(Has(TaskStatusText(id), card));

	// ...and after it is collected.
	subagent::Complete(id, true, "Maja replies:\n\nDone.");
	const std::string after = TaskStatusText(id);
	CHECK(Has(after, card));
	CHECK(Has(after, "Done."));
}

TEST_CASE("TaskStatus still answers to the short task-N id")
{
	// Backward compatibility: a caller that holds only the short counter
	// form — an older transcript, a habit — still reaches the task.
	TempProject project("short");
	std::string error;

	const std::string id = subagent::BeginOnBoard("Maja: rerun T98",
		project.Root(), "Rerun T98.", "Maja", "Olof", &error);
	REQUIRE_FALSE(id.empty());
	const std::string card = subagent::Get(id).card;
	const std::string shortId = ShortIdOf(id);

	// The id StartTask returns is the board-unique form, so it is longer
	// than the bare counter. (Before this change it WAS the bare counter,
	// which is the very thing that could collide.)
	CHECK(id != shortId);

	const subagent::Status viaShort = subagent::Get(shortId);
	REQUIRE(viaShort.known);
	CHECK(viaShort.id == id);
	CHECK(viaShort.card == card);

	subagent::Complete(id, true, "short reply");
	const std::string text = TaskStatusText(shortId);
	CHECK(Has(text, "short reply"));
	CHECK(Has(text, card));

	// A counter nobody was handed is still "no such task", not a guess.
	CHECK_FALSE(subagent::Get("task-987654").known);
	CHECK_FALSE(subagent::Get("task-").known);
}

TEST_CASE("an Assign card carries no task id")
{
	// Assign posts a card that nothing runs. It has no task, so it must not
	// grow an id attribute or a body line — its behaviour is unchanged.
	TempProject project("assign");
	const std::string path = board::Post(project.Root(),
		"Check the bench inventory.", "Signe", "Olof");
	REQUIRE_FALSE(path.empty());

	CHECK(AttrOf(path, "claude:task_id").empty());
	CHECK(TaskLines(ReadFile(path)).empty());
	CHECK_FALSE(Has(ReadFile(path), "Task:"));
	// And it is still To do, with exactly the request as its body.
	board::Task t;
	REQUIRE(board::Read(path, t));
	CHECK(t.status == board::Status::Todo);
	CHECK(ReadFile(path) == "Check the bench inventory.\n");
}


// ── 3. The same person, two tasks, close together ──────────────────────

TEST_CASE("two tasks to one person back to back get two cards, each matched to its own reply")
{
	TempProject project("pair");
	std::string error;

	// The hard case: identical request text, same person, same second. The
	// old matching by assignee and time cannot tell these cards apart.
	const std::string first = subagent::BeginOnBoard("Maja: rerun",
		project.Root(), "Rerun the bench.", "Maja", "Olof", &error);
	const std::string second = subagent::BeginOnBoard("Maja: rerun",
		project.Root(), "Rerun the bench.", "Maja", "Olof", &error);
	REQUIRE_FALSE(first.empty());
	REQUIRE_FALSE(second.empty());
	CHECK(first != second);
	REQUIRE(project.Cards().size() == 2);

	const std::string cardFirst  = subagent::Get(first).card;
	const std::string cardSecond = subagent::Get(second).card;
	REQUIRE_FALSE(cardFirst.empty());
	REQUIRE_FALSE(cardSecond.empty());
	CHECK(cardFirst != cardSecond);

	// Two different stored ids, each the one its StartTask returned.
	const std::string attrFirst  = AttrOf(cardFirst,  "claude:task_id");
	const std::string attrSecond = AttrOf(cardSecond, "claude:task_id");
	CHECK_FALSE(attrFirst.empty());
	CHECK_FALSE(attrSecond.empty());
	CHECK(attrFirst != attrSecond);
	CHECK(attrFirst == first);
	CHECK(attrSecond == second);

	// Finish in the opposite order from starting, so a match by order or
	// by time would swap the replies.
	subagent::Complete(second, true, "Maja replies:\n\nSECOND-REPLY");
	subagent::Complete(first,  true, "Maja replies:\n\nFIRST-REPLY");

	const std::string bodyFirst  = ReadFile(cardFirst);
	const std::string bodySecond = ReadFile(cardSecond);
	CHECK(Has(bodyFirst,  "FIRST-REPLY"));
	CHECK_FALSE(Has(bodyFirst,  "SECOND-REPLY"));
	CHECK(Has(bodySecond, "SECOND-REPLY"));
	CHECK_FALSE(Has(bodySecond, "FIRST-REPLY"));

	// And from the other direction: the id on each card collects the reply
	// on that card.
	const std::string viaFirst  = TaskStatusText(AttrOf(cardFirst,  "claude:task_id"));
	const std::string viaSecond = TaskStatusText(AttrOf(cardSecond, "claude:task_id"));
	CHECK(Has(viaFirst, "FIRST-REPLY"));
	CHECK_FALSE(Has(viaFirst, "SECOND-REPLY"));
	CHECK(Has(viaFirst, cardFirst));
	CHECK(Has(viaSecond, "SECOND-REPLY"));
	CHECK_FALSE(Has(viaSecond, "FIRST-REPLY"));
	CHECK(Has(viaSecond, cardSecond));
}


// ── 4. Unique across the board, not just within a process ──────────────

TEST_CASE("cards made by separate processes never share a stored task id")
{
	// A real restart: each child is this binary run afresh, so its
	// counters start from nothing — the situation in which two sessions,
	// or a session and its own restart, both produced a "task-1" card.
	TempProject project("procs");
	std::string error;

	const std::string outA = RunChild(project.Root(), "Maja");
	const std::string outB = RunChild(project.Root(), "Maja");
	const std::string idA = Field(outA, "id");
	const std::string idB = Field(outB, "id");
	REQUIRE_FALSE(idA.empty());
	REQUIRE_FALSE(idB.empty());

	// The parent is a third session on the same board.
	const std::string idC = subagent::BeginOnBoard("Maja: third",
		project.Root(), "Parent's own task.", "Maja", "Olof", &error);
	REQUIRE_FALSE(idC.empty());

	// What each returned...
	const std::set<std::string> returned = { idA, idB, idC };
	CHECK(returned.size() == 3);

	// ...and what is stored on the board, which is what must not collide.
	REQUIRE(project.Cards().size() == 3);
	std::set<std::string> stored;
	for (const std::string& card : project.Cards()) {
		const std::string attr = AttrOf(card, "claude:task_id");
		CHECK_FALSE(attr.empty());
		stored.insert(attr);
		// The body line agrees with the attribute on every card.
		const std::vector<std::string> lines = TaskLines(ReadFile(card));
		REQUIRE(lines.size() == 1);
		CHECK(lines.front() == attr);
	}
	CHECK(stored.size() == 3);

	// Each child's stored id is the one it returned.
	CHECK(stored.count(idA) == 1);
	CHECK(stored.count(idB) == 1);
	CHECK(stored.count(idC) == 1);
}

TEST_CASE("ids made within one process stay distinct across many tasks")
{
	TempProject project("many");
	std::string error;
	std::set<std::string> ids;
	for (int i = 0; i < 5; ++i) {
		const std::string id = subagent::BeginOnBoard("Maja: n",
			project.Root(), "Task number " + std::to_string(i), "Maja",
			"Olof", &error);
		REQUIRE_FALSE(id.empty());
		ids.insert(id);
		subagent::Complete(id, true, "ok");
	}
	CHECK(ids.size() == 5);
	std::set<std::string> stored;
	for (const std::string& card : project.Cards())
		stored.insert(AttrOf(card, "claude:task_id"));
	CHECK(stored == ids);
}


// ── Entry point ─────────────────────────────────────────────────────────

int main(int argc, char** argv)
{
	// Child mode: open one person-task on the given board and leave it
	// running, reporting what StartTask returned. Used by the cross-process
	// test; never reached under a normal run.
	if (argc >= 4 && std::string(argv[1]) == "--post-card") {
		std::string error;
		const std::string id = subagent::BeginOnBoard(
			std::string(argv[3]) + ": child task", argv[2],
			"Work from a child process.", argv[3], "Olof", &error);
		printf("id=%s\ncard=%s\n", id.c_str(),
		       id.empty() ? "" : subagent::Get(id).card.c_str());
		return id.empty() ? 1 : 0;
	}

	char resolved[PATH_MAX];
	gSelf = realpath(argv[0], resolved) != nullptr ? resolved : argv[0];

	doctest::Context context;
	context.applyCommandLine(argc, argv);
	return context.run();
}
