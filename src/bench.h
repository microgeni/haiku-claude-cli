// bench.h — a project's test benches and whether each is free.
//
// A bench is a shared test machine reached over ssh (WebPositive2 has
// taurus and rpi500p). WP2 guards them with an advisory reservation,
// `bench-claim`, run ON the bench: `bench-claim query` exits 0 free,
// 1 held by someone else, 2 held by you, 3 stale, 4 clock anomaly, and
// prints one line saying who holds it, for which card, and for how long.
// This module reads that — nothing here takes or releases a claim.
//
// The list is <project>/.claude/benches, beside the team file:
//
//     # name | ssh target | probe command (optional)
//     taurus  | user@taurus.microgeni.synology.me |
//     rpi500p | rpi500p | bash -lc "bench-claim query"
//     mini    | mini    | true
//
// The probe defaults to `bench-claim query`. It is a remote command, run
// by the bench's own shell — ssh is exec'd locally with no shell of ours.
//
// Pure std + POSIX (fork/exec/poll), so it unit-tests off Haiku.
#ifndef HAIKU_CLAUDE_CLI_BENCH_H
#define HAIKU_CLAUDE_CLI_BENCH_H

#include <atomic>
#include <condition_variable>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bench {

struct Bench {
	std::string name;
	std::string target;   // ssh destination: host alias or user@host
	std::string probe;    // remote command; "" = kDefaultProbe
};

extern const char* const kDefaultProbe;   // "bench-claim query"

enum class State {
	Unknown,   // not probed yet
	Idle,      // FREE
	InUse,     // held by someone else
	Yours,     // held by $BENCH_HOLDER
	Stale,     // claim expired or its pid is gone — breakable
	Clock,     // bench-claim reports a clock anomaly
	Online,    // reachable, but no bench-claim answer (another probe, or none)
	Offline    // ssh failed or timed out
};

// What one probe found.
struct Status {
	std::string name;
	State       state = State::Unknown;
	std::string summary;   // short, for the row: "Maja Rosén · T139 · 28 min left"
	std::string detail;    // the full bench-claim line (or the error), for a tooltip
	time_t      checked = 0;
};

// Human word for a state: "Idle", "In use", …
const char* StateName(State s);

// <project>/.claude/benches, or "" for no project.
std::string Path(const std::string& projectDir);

// Parse the file text. Blank lines and '#' comments are ignored, fields
// trimmed; a line needs a name and a target. Pure; exposed for tests.
std::vector<Bench> Parse(const std::string& text);

// Load the project's benches. No file (or no project) = no benches.
std::vector<Bench> Load(const std::string& projectDir);

// Classify a finished probe. `exitCode` is ssh's exit status (255 =
// ssh itself failed), `timedOut` whether it was killed, `output` its
// stdout+stderr, `me` the local BENCH_HOLDER ("" = nobody is "you").
// Pure; this is the part the tests pin down.
Status Classify(const Bench& b, int exitCode, bool timedOut,
                const std::string& output, const std::string& me);

// Run one probe over ssh and classify it. Blocks up to `timeoutSec`.
// Returns early (as Offline, "cancelled") when *cancel becomes true.
Status Probe(const Bench& b, int timeoutSec, const std::string& me,
             const std::atomic<bool>* cancel = nullptr);

// Polls a set of benches on a thread of its own: all in parallel, every
// `periodSec`, and at once on Refresh(). `onChange` is called from that
// thread after each round; read the results with Snapshot(). Never blocks
// its owner for longer than it takes a probe to notice the stop flag.
class Monitor {
public:
	Monitor(std::function<void()> onChange, int periodSec = 60);
	~Monitor();
	Monitor(const Monitor&)            = delete;
	Monitor& operator=(const Monitor&) = delete;

	// Replace the list; statuses of benches still present are kept, and a
	// round starts at once when it changed.
	void SetBenches(const std::vector<Bench>& benches);
	void Refresh();
	std::vector<Status> Snapshot() const;

private:
	void _Run();

	std::function<void()>   fOnChange;
	const int               fPeriod;
	mutable std::mutex      fMutex;
	std::condition_variable fWake;
	std::vector<Bench>      fBenches;
	std::vector<Status>     fStatus;
	bool                    fKick = false;
	std::atomic<bool>       fStop { false };
	std::thread             fThread;
};

}  // namespace bench

#endif  // HAIKU_CLAUDE_CLI_BENCH_H
