// bench.cpp — see bench.h.
#include "bench.h"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace bench {

const char* const kDefaultProbe = "bench-claim query";

namespace {

std::string Trim(const std::string& s)
{
	size_t b = 0, e = s.size();
	while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
	while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
	return s.substr(b, e - b);
}

std::string Lower(std::string s)
{
	for (char& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

bool StartsWith(const std::string& s, const char* p)
{
	return s.rfind(p, 0) == 0;
}

// The value of `key=` in a bench-claim line: up to the next " word=" (a
// holder is a person's name and has spaces in it), or the end.
std::string Field(const std::string& line, const std::string& key)
{
	const std::string k = " " + key + "=";
	size_t at = line.find(k);
	if (at == std::string::npos) return std::string();
	at += k.size();
	size_t end = at;
	while (end < line.size()) {
		const size_t sp = line.find(' ', end);
		if (sp == std::string::npos) { end = line.size(); break; }
		// Does a "word=" start after this space?
		size_t w = sp + 1;
		while (w < line.size() && (std::isalnum(static_cast<unsigned char>(line[w]))
		                           || line[w] == '_'))
			++w;
		if (w > sp + 1 && w < line.size() && line[w] == '=') { end = sp; break; }
		end = sp + 1;
	}
	return Trim(line.substr(at, end - at));
}

// "1694s" -> "28 min left"; "" when unparseable.
std::string LeftText(const std::string& left)
{
	if (left.empty()) return std::string();
	char* endp = nullptr;
	const long secs = std::strtol(left.c_str(), &endp, 10);
	if (endp == left.c_str()) return std::string();
	if (secs <= 0) return "expired";
	if (secs < 90) return std::to_string(secs) + " s left";
	if (secs < 5400) return std::to_string((secs + 30) / 60) + " min left";
	return std::to_string((secs + 1800) / 3600) + " h left";
}

// "Maja Rosén · T139 · 28 min left", skipping missing parts.
std::string HeldSummary(const std::string& line)
{
	std::string holder = Field(line, "holder");
	const std::string you = " (you)";
	if (holder.size() > you.size()
	    && holder.compare(holder.size() - you.size(), you.size(), you) == 0)
		holder.resize(holder.size() - you.size());
	std::string out = holder.empty() ? std::string("someone") : holder;
	const std::string card = Field(line, "card");
	if (!card.empty() && card != "-") out += " \xC2\xB7 " + card;   // ·
	const std::string left = LeftText(Field(line, "left"));
	if (!left.empty()) out += " \xC2\xB7 " + left;
	return out;
}

// The bench-claim status line in the output, skipping login-shell noise
// ("Welcome to the Haiku shell."). "" when there is none.
std::string ClaimLine(const std::string& output)
{
	std::istringstream in(output);
	std::string line;
	while (std::getline(in, line)) {
		const std::string t = Trim(line);
		if (StartsWith(t, "FREE ") || StartsWith(t, "HELD") || StartsWith(t, "STALE")
		    || StartsWith(t, "TAKING"))
			return t;
	}
	return std::string();
}

// Last non-empty line, for an error detail.
std::string LastLine(const std::string& output)
{
	std::istringstream in(output);
	std::string line, last;
	while (std::getline(in, line))
		if (!Trim(line).empty()) last = Trim(line);
	return last;
}

}  // namespace


const char* StateName(State s)
{
	switch (s) {
	case State::Unknown: return "Checking\xE2\x80\xA6";   // …
	case State::Idle:    return "Idle";
	case State::InUse:   return "In use";
	case State::Yours:   return "Yours";
	case State::Stale:   return "Stale claim";
	case State::Clock:   return "Clock problem";
	case State::Online:  return "Online";
	case State::Offline: return "Offline";
	}
	return "?";
}


std::string Path(const std::string& projectDir)
{
	if (projectDir.empty()) return std::string();
	std::string base = projectDir;
	while (base.size() > 1 && base.back() == '/') base.pop_back();
	return base + "/.claude/benches";
}


std::vector<Bench> Parse(const std::string& text)
{
	std::vector<Bench> out;
	std::istringstream in(text);
	std::string line;
	while (std::getline(in, line)) {
		const std::string t = Trim(line);
		if (t.empty() || t[0] == '#') continue;
		std::string f[3];
		size_t start = 0;
		for (int i = 0; i < 3; ++i) {
			// The probe is the rest of the line: it may contain '|' itself.
			const size_t bar = (i < 2) ? t.find('|', start) : std::string::npos;
			f[i] = Trim(t.substr(start, bar == std::string::npos
			                            ? std::string::npos : bar - start));
			if (bar == std::string::npos) break;
			start = bar + 1;
		}
		if (f[0].empty() || f[1].empty()) continue;
		out.push_back({ f[0], f[1], f[2] });
	}
	return out;
}


std::vector<Bench> Load(const std::string& projectDir)
{
	const std::string path = Path(projectDir);
	if (path.empty()) return {};
	std::ifstream in(path);
	if (!in) return {};
	std::ostringstream ss;
	ss << in.rdbuf();
	return Parse(ss.str());
}


Status Classify(const Bench& b, int exitCode, bool timedOut,
                const std::string& output, const std::string& me)
{
	Status s;
	s.name    = b.name;
	s.checked = std::time(nullptr);

	if (timedOut) {
		s.state   = State::Offline;
		s.summary = "no answer";
		s.detail  = "ssh " + b.target + ": timed out";
		return s;
	}
	// 255 is ssh's own failure (unreachable, refused, auth, host key).
	if (exitCode == 255) {
		s.state   = State::Offline;
		s.summary = "unreachable";
		const std::string why = LastLine(output);
		s.detail  = "ssh " + b.target + ": "
		          + (why.empty() ? std::string("connection failed") : why);
		return s;
	}

	const std::string line = ClaimLine(output);
	if (line.empty()) {
		// Reachable, but no reservation answer: a custom probe (mini's
		// `true`), or bench-claim missing / failing.
		s.state = State::Online;
		const std::string last = LastLine(output);
		const bool wantedClaim = b.probe.empty()
			|| b.probe.find("bench-claim") != std::string::npos;
		if (wantedClaim && (exitCode == 127 || last.find("not found") != std::string::npos)) {
			s.summary = "no bench-claim";
			s.detail  = "bench-claim is not installed on " + b.name + ": " + last;
		} else if (exitCode != 0) {
			s.summary = "probe failed (exit " + std::to_string(exitCode) + ")";
			s.detail  = last;
		} else {
			s.summary = wantedClaim ? std::string("no reservation info") : std::string();
			s.detail  = last.empty() ? "reachable" : last;
		}
		return s;
	}

	s.detail = line;
	if (StartsWith(line, "FREE")) {
		s.state = State::Idle;
		return s;
	}
	if (StartsWith(line, "STALE")) {
		s.state   = State::Stale;
		s.summary = HeldSummary(line);
		return s;
	}
	if (StartsWith(line, "TAKING")) {
		s.state   = State::InUse;
		s.summary = "being taken";
		return s;
	}
	// HELD, or "HELD? clock anomaly".
	if (exitCode == 4 || line.find("clock anomaly") != std::string::npos) {
		s.state   = State::Clock;
		s.summary = HeldSummary(line);
		return s;
	}
	// Whose: the local BENCH_HOLDER against the holder field. The remote
	// "(you)" means nothing here — ssh does not carry our environment.
	std::string holder = Field(line, "holder");
	const std::string you = " (you)";
	if (holder.size() > you.size()
	    && holder.compare(holder.size() - you.size(), you.size(), you) == 0)
		holder.resize(holder.size() - you.size());
	const bool mine = !me.empty() && Lower(Trim(holder)) == Lower(Trim(me));
	s.state   = mine ? State::Yours : State::InUse;
	s.summary = HeldSummary(line);
	return s;
}


Status Probe(const Bench& b, int timeoutSec, const std::string& me,
             const std::atomic<bool>* cancel)
{
	const std::string remote = b.probe.empty() ? std::string(kDefaultProbe) : b.probe;
	const std::string connect = "ConnectTimeout=" + std::to_string(
		timeoutSec > 2 ? timeoutSec - 1 : 1);
	// Built before fork: the child may only exec.
	std::vector<std::string> args = {
		"ssh", "-o", "BatchMode=yes", "-o", connect,
		"-o", "LogLevel=ERROR", b.target, remote
	};
	std::vector<char*> argv;
	for (std::string& a : args) argv.push_back(&a[0]);
	argv.push_back(nullptr);

	int fds[2];
	if (pipe(fds) != 0)
		return Classify(b, 255, false, "cannot create pipe", me);

	const pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return Classify(b, 255, false, "cannot fork", me);
	}
	if (pid == 0) {
		const int devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0) dup2(devnull, STDIN_FILENO);
		dup2(fds[1], STDOUT_FILENO);
		dup2(fds[1], STDERR_FILENO);
		close(fds[0]);
		close(fds[1]);
		execvp("ssh", argv.data());  // flawfinder: ignore
		_exit(127);
	}
	close(fds[1]);

	std::string output;
	bool timedOut = false;
	const auto deadline = std::chrono::steady_clock::now()
	                    + std::chrono::seconds(timeoutSec);
	for (;;) {
		if ((cancel != nullptr && cancel->load())
		    || std::chrono::steady_clock::now() >= deadline) {
			timedOut = true;
			kill(pid, SIGKILL);
			break;
		}
		pollfd p { fds[0], POLLIN, 0 };
		const int r = poll(&p, 1, 100);
		if (r < 0 && errno != EINTR) break;
		if (r > 0) {
			char buf[1024];
			const ssize_t n = read(fds[0], buf, sizeof(buf));
			if (n <= 0) break;   // EOF: the child is done writing
			if (output.size() < 16384) output.append(buf, static_cast<size_t>(n));
		}
	}
	close(fds[0]);

	int status = 0;
	// After EOF the child may still be exiting; after SIGKILL it is dying.
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
	if (cancel != nullptr && cancel->load()) {
		Status s = Classify(b, 255, true, output, me);
		s.detail = "cancelled";
		return s;
	}
	const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 255;
	return Classify(b, code, timedOut, output, me);
}


// ── Monitor ──────────────────────────────────────────────────────────

Monitor::Monitor(std::function<void()> onChange, int periodSec)
	:
	fOnChange(std::move(onChange)),
	fPeriod(periodSec > 5 ? periodSec : 5)
{
	fThread = std::thread([this] { _Run(); });
}


Monitor::~Monitor()
{
	{
		std::lock_guard<std::mutex> lock(fMutex);
		fStop.store(true);
	}
	fWake.notify_all();
	// Probes watch fStop and kill their ssh, so this is quick.
	if (fThread.joinable()) fThread.join();
}


void Monitor::SetBenches(const std::vector<Bench>& benches)
{
	{
		std::lock_guard<std::mutex> lock(fMutex);
		bool same = benches.size() == fBenches.size();
		for (size_t i = 0; same && i < benches.size(); ++i)
			same = benches[i].name == fBenches[i].name
			    && benches[i].target == fBenches[i].target
			    && benches[i].probe == fBenches[i].probe;
		if (same) return;
		// Keep what is known about benches that are still listed, so an
		// edit to one line does not blank every row back to "Checking".
		std::vector<Status> next;
		for (const Bench& b : benches) {
			Status s;
			s.name = b.name;
			for (const Status& old : fStatus)
				if (old.name == b.name) { s = old; break; }
			next.push_back(s);
		}
		fBenches = benches;
		fStatus  = std::move(next);
		fKick    = true;
	}
	fWake.notify_all();
	if (fOnChange) fOnChange();
}


void Monitor::Refresh()
{
	{
		std::lock_guard<std::mutex> lock(fMutex);
		fKick = true;
	}
	fWake.notify_all();
}


std::vector<Status> Monitor::Snapshot() const
{
	std::lock_guard<std::mutex> lock(fMutex);
	return fStatus;
}


void Monitor::_Run()
{
	const char* holder = std::getenv("BENCH_HOLDER");  // flawfinder: ignore
	const std::string me = holder != nullptr ? holder : "";
	std::unique_lock<std::mutex> lock(fMutex);
	for (;;) {
		fWake.wait_for(lock, std::chrono::seconds(fPeriod),
		               [this] { return fStop.load() || fKick; });
		if (fStop.load()) return;
		fKick = false;
		const std::vector<Bench> benches = fBenches;
		if (benches.empty()) continue;
		lock.unlock();

		// All at once: one dead host must not delay the others' answers.
		std::vector<Status> results(benches.size());
		std::vector<std::thread> probes;
		for (size_t i = 0; i < benches.size(); ++i)
			probes.emplace_back([&, i] {
				results[i] = Probe(benches[i], 12, me, &fStop);
			});
		for (std::thread& t : probes) t.join();

		lock.lock();
		if (fStop.load()) return;
		// Only if the list did not change while probing.
		if (fBenches.size() == benches.size()) {
			bool same = true;
			for (size_t i = 0; same && i < benches.size(); ++i)
				same = fBenches[i].name == benches[i].name
				    && fBenches[i].target == benches[i].target;
			if (same) fStatus = results;
		}
		lock.unlock();
		if (fOnChange) fOnChange();
		lock.lock();
	}
}

}  // namespace bench
