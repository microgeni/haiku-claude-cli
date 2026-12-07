#include "repl.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <langinfo.h>
#include <poll.h>
#include <string>
#include <sys/stat.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <fstream>
#include <sys/wait.h>
#include <iostream>
#include <vector>

#include <editline/readline.h>
#include "paths.h"
#include "input_sanitize.h"
#include "owner_relay.h"
#include "tui.h"
#include "utf8_input.h"

// ---------------------------------------------------------------------------
// Bracketed-paste support
//
// When the terminal has bracketed paste enabled (\e[?2004h) it wraps any
// paste with \e[200~ ... \e[201~.  libedit's internal trie sees the raw
// escape bytes and either inserts garbage characters or silently drops
// the sequence, so we intercept them ourselves in a custom rl_getc_function
// that sits between the terminal and libedit.
//
// Strategy:
//   • Normal characters are returned one-at-a-time as usual.
//   • When we see \e[200~ we enter "paste mode": we read the entire paste
//     body up to \e[201~ into g_paste_buf and set g_paste_pos = 0.
//   • While g_paste_pos < g_paste_buf.size() we return characters from
//     the buffer.  Newlines in the paste (\n or \r\n) are converted to
//     the two-character sequence '\\' '\n' so that libedit calls
//     soft_newline for each one, triggering backslash-continuation and
//     keeping the existing read_message() logic happy.
// ---------------------------------------------------------------------------

namespace {

std::string g_paste_buf;
size_t      g_paste_pos = 0;

// True once LC_CTYPE is a UTF-8 locale, which is when bracketed_getc()
// hands libedit whole code points instead of bytes (see Init()).
bool                  g_utf8_input = false;
utf8_input::Assembler g_utf8;

// Set once after libedit initialises its termios so that Enter (CR)
// and Ctrl+J (LF) are distinguishable in bracketed_getc.
// With ICRNL set, CR→LF so Enter and Ctrl+J both arrive as 0x0A.
// With INLCR set, LF→CR so Ctrl+J arrives as 0x0D (same as Enter).
// Clearing both flags keeps CR=0x0D (Enter) and LF=0x0A (Ctrl+J).
bool g_cr_lf_fixed = false;

void fix_cr_lf_translation() {
    if (g_cr_lf_fixed) return;
    if (!isatty(fileno(stdin))) return;
    struct termios t;
    if (tcgetattr(fileno(stdin), &t) == 0) {
        t.c_iflag &= ~(ICRNL | INLCR);
        tcsetattr(fileno(stdin), TCSANOW, &t);
    }
    g_cr_lf_fixed = true;
}

// Set to true by RequestClearEditBuffer(); consumed by raw_getc_or_wake()
// when the wake pipe fires, replacing the old rl_event_hook mechanism
// (which breaks rl_getc_function on Haiku libedit — see Init() comment).
std::atomic<bool> g_clear_edit_buffer_requested{false};

// Set by bracketed_getc() when Ctrl+G is pressed; consumed by
// ReadMessage(), which runs the editor between readline() calls where
// libedit has already restored the terminal.
std::atomic<bool> g_editor_requested{false};

// Live-prompt-during-a-turn state. g_abort_requested is set by the
// worker; the parked line and the "this was an abort" flag are written
// only on the REPL thread, inside the getc callback.
std::atomic<bool> g_abort_requested{false};
std::atomic<bool> g_abort_happened{false};
std::string       g_parked_line;
std::atomic<bool> g_turn_active{false};

// Editor preference from config ("editor" key). Empty means fall back
// to the environment and then to whatever is installed.
std::string g_editor_pref;

// Self-pipe used to wake the blocking poll() in raw_getc_or_wake().
// g_wake_pipe[0] = read end (polled alongside stdin).
// g_wake_pipe[1] = write end (written by tui::WakeReadMessage()).
// Both set to -1 until Init() creates them.
int g_wake_pipe[2] = {-1, -1};

// When true, stdin fd (0) is redirected to a blocking pipe so libedit's
// internal read() calls block instead of consuming tty bytes while
// SelectOption() is running.
std::atomic<bool> g_stdin_blocked{false};

// File descriptors used for stdin blocking.
int g_real_tty_fd   = -1;           // dup() of the original stdin (the real tty)
int g_block_pipe[2] = {-1, -1};     // pipe: [0]=read end (used as fd 0 when blocking),
                                     //       [1]=write end (written to unblock libedit)

// Original terminal settings saved at Init() time — before libedit or
// EscInterruptGuard touch them.  Restored by Deinit() as a safety net
// so the shell always inherits a sane (cooked+echo) tty.
struct termios g_saved_termios {};
bool           g_saved_termios_valid = false;

// Read one raw byte from stdin, also watching g_wake_pipe[0].
// The wake pipe is written by BlockStdin()/UnblockStdin() (and
// RequestClearEditBuffer()) so the poll() breaks promptly when
// SelectOption() takes over or releases the tty. Returns EOF on real
// EOF or unrecoverable error.
static int raw_getc_or_wake(FILE* f) {
    while (true) {
        const int stdin_fd = fileno(f);
        const int wake_fd  = g_wake_pipe[0];

        if (wake_fd < 0) {
            int c;
            do { c = fgetc(f); } while (c == EOF && errno == EINTR);
            return c;
        }

        const bool blocked = g_stdin_blocked.load();

        struct pollfd pfds[2];
        pfds[0].fd      = stdin_fd;
        pfds[0].events  = blocked ? 0 : POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd      = wake_fd;
        pfds[1].events  = POLLIN;
        pfds[1].revents = 0;
        const int nfds = blocked ? 1 : 2;

        // Block until a keystroke or a wake-pipe byte arrives.
        const int r = ::poll(pfds + (blocked ? 1 : 0), nfds, -1);
        if (r < 0) {
            if (errno == EINTR) continue;
            return EOF;
        }

        bool stdin_ready = !blocked && (pfds[0].revents & POLLIN);

        const struct pollfd& wake_pfd = pfds[1];
        if (wake_pfd.revents & (POLLIN | POLLHUP)) {
            char discard[64];
            ::read(wake_fd, discard, sizeof(discard));
            // If we just transitioned from blocked→unblocked (UnblockStdin()
            // ran while we were polling), flush the kernel tty input buffer
            // now so a keystroke that slipped in while SelectOption() owned
            // the menu doesn't surface as a spurious readline() return.
            if (blocked && !g_stdin_blocked.load()) {
                if (isatty(stdin_fd))
                    ::tcflush(stdin_fd, TCIFLUSH);
                stdin_ready = false;
            }
            if (!g_stdin_blocked.load() && g_clear_edit_buffer_requested.exchange(false)) {
                rl_replace_line("", 0);
                rl_point = 0;
            }
            // The turn this prompt was running alongside has finished.
            // Park what is being typed - on this thread, where touching
            // libedit state is safe - and hand libedit a CR so its
            // readline() returns immediately. The caller puts the text
            // back with RestoreInput(). See repl.h.
            if (!g_stdin_blocked.load() && g_abort_requested.exchange(false)) {
                g_parked_line.assign(rl_line_buffer ? rl_line_buffer : "");
                g_abort_happened.store(true);
                rl_replace_line("", 0);
                rl_point = 0;
                return '\r';
            }
            // A worker thread is waiting for something that must run on
            // the thread that owns the terminal - a tool permission
            // prompt. Serve it here, with the in-progress line parked
            // and put back afterwards, so the menu neither steals the
            // tty nor discards what the user had typed. See
            // owner_relay.h.
            if (!g_stdin_blocked.load() && owner_relay::HasPending()) {
                std::string parked(rl_line_buffer ? rl_line_buffer : "");
                const int   parkedPoint = rl_point;
                if (!parked.empty()) {
                    rl_replace_line("", 0);
                    rl_point = 0;
                    rl_redisplay();
                }
                while (owner_relay::ServePending()) {}
                if (!parked.empty()) {
                    rl_replace_line(parked.c_str(), 0);
                    rl_point = parkedPoint <= static_cast<int>(parked.size())
                             ? parkedPoint : static_cast<int>(parked.size());
                    rl_redisplay();
                }
            }
        }

        // Stdin ready — return the keystroke.
        if (stdin_ready) {
            unsigned char buf;
            const ssize_t n = ::read(stdin_fd, &buf, 1);
            if (n == 1) return static_cast<int>(buf);
            if (n == 0) return EOF;
            if (errno == EINTR || errno == EAGAIN) continue;
            return EOF;
        }
        continue;
    }
}

// Convenience wrapper keeping the old name for callers inside this file.
static int raw_getc(FILE* f) {
    return raw_getc_or_wake(f);
}

// Consume characters from `f` until the CSI terminator sequence `seq`
// has been fully matched or we time out / hit EOF.  Returns true if the
// sequence was consumed, false on EOF.  We read char-by-char matching
// seq[matched..]; unmatched characters are appended to `buf`.
static bool consume_until(FILE* f, const char* seq, std::string& buf) {
    const size_t seqlen = strlen(seq);
    size_t matched = 0;
    while (matched < seqlen) {
        const int c = raw_getc(f);
        if (c == EOF) return false;
        if (static_cast<char>(c) == seq[matched]) {
            ++matched;
        } else {
            // False start — flush partially matched prefix into buf.
            buf.append(seq, matched);
            matched = 0;
            buf.push_back(static_cast<char>(c));
            // Re-check this character against seq[0].
            if (static_cast<char>(c) == seq[0]) matched = 1;
        }
    }
    return true;
}

// Custom rl_getc_function: intercepts \e[200~ and replays the paste
// body with newlines converted to backslash-continuation sequences.
//
// Key design constraint: we must NOT speculatively over-read bytes from
// any ESC[ sequence that turns out not to be a bracketed-paste start.
// The old code read exactly 4 bytes after ESC[ and compared them to
// "200~".  This caused two problems:
//   1. Short sequences (e.g. \e[2h, 2 bytes after [) left the last
//      raw_getc() blocking on user input.
//   2. Long sequences (e.g. cursor-position reports \e[12;34R, 6 bytes
//      after [) had their trailing bytes permanently lost — they were
//      never stashed in g_paste_buf — which corrupted libedit's key
//      FSM and caused it to swallow the user's first Enter keypress.
//
// Fix: read one byte at a time, matching against "200~" as a prefix.
// Stop as soon as the accumulated bytes either:
//   (a) fully match "200~"                   → handle paste
//   (b) diverge from "200~" AND we hit a CSI → stash all bytes, return ESC
//       final byte (0x40–0x7E per ECMA-48)
//   (c) diverge from "200~" on a non-final   → keep reading until we
//       byte (e.g. '1' in a CPR \e[12;34R)     hit a final byte, then
//                                               stash everything & return ESC
//
// This ensures every byte of any CSI sequence that isn't \e[200~ is
// faithfully preserved in g_paste_buf and replayed to libedit.
static int bracketed_getc_impl(FILE* f) {
    fix_cr_lf_translation();

    // Drain any bytes that were stashed into g_paste_buf by a previous
    // call (e.g. when a non-paste CSI sequence like an arrow key arrived
    // as \e[A: we returned '\x1b' and stored "[A" in g_paste_buf).
    // Without this, the buffered bytes are silently lost because every
    // call starts by reading a fresh byte from the terminal.
    if (g_paste_pos < g_paste_buf.size())
        return static_cast<unsigned char>(g_paste_buf[g_paste_pos++]);
    g_paste_buf.clear();
    g_paste_pos = 0;

    const int c = raw_getc(f);
    if (c == EOF) return c;

    // Ctrl+G (0x07) — hand the line to $EDITOR.
    //
    // Bound here rather than with rl_set_key for the same reason Ctrl+J
    // is: Haiku's libedit ignores key bindings for bare control bytes
    // once a custom rl_getc_function is installed. Returning CR makes
    // libedit accept the line immediately; ReadMessage() sees the flag,
    // opens the editor seeded with whatever had been typed, and returns
    // the edited text instead. So the partially-typed line is carried
    // into the editor rather than thrown away.
    if (c == '\x07') {
        g_editor_requested.store(true);
        return '\r';
    }

    // Ctrl+J (0x0A) — soft newline.
    // After fix_cr_lf_translation() clears ICRNL/INLCR, Enter sends
    // 0x0D and Ctrl+J sends 0x0A — they are now distinguishable.
    if (c == '\x0a') {
        g_paste_buf.clear();
        g_paste_buf.push_back('\\');
        g_paste_buf.push_back('\n');
        g_paste_pos = 0;
        return static_cast<unsigned char>(g_paste_buf[g_paste_pos++]);
    }

    // Fast path: not the start of an escape sequence.
    if (c != '\x1b') return c;

    // Peek at the next byte.
    const int c2 = raw_getc(f);
    if (c2 == EOF) return '\x1b';  // lone ESC

    if (c2 != '[') {
        // ESC followed by a non-CSI byte.
        //
        // Alt+Enter (the primary soft-newline key on Haiku Terminal)
        // sends ESC \r (0x1B 0x0D).  We handle it here directly rather
        // than relying on libedit's meta-keymap dispatch, because
        // Haiku's libedit does not reliably route ESC-prefixed bytes
        // through rl_bind_key_in_map(emacs_meta_keymap) when a custom
        // rl_getc_function is installed.
        //
        // Inject the backslash-continuation wire format ("\\\n") into
        // g_paste_buf so the next two bracketed_getc calls return '\'
        // then '\n', which libedit sees as: insert '\', then accept
        // line — exactly what soft_newline() does.
        if (c2 == '\r' || c2 == '\n') {
            g_paste_buf.clear();
            g_paste_buf.push_back('\\');
            g_paste_buf.push_back('\n');
            g_paste_pos = 0;
            return static_cast<unsigned char>(g_paste_buf[g_paste_pos++]);
        }

        // Any other ESC+X sequence: return ESC now, stash c2 for the
        // next call so libedit sees the full two-byte sequence.
        g_paste_buf.clear();
        g_paste_buf.push_back(static_cast<char>(c2));
        g_paste_pos = 0;
        return '\x1b';
    }

    // We have ESC '['.  Read bytes one at a time, accumulating into
    // `acc`, until we can determine whether this is \e[200~ or not.
    // "200~" is the bracketed-paste opener; anything else is a CSI
    // sequence we must replay verbatim (cursor-position reports,
    // terminal responses, etc.).
    static constexpr char kTarget[] = "200~";
    static constexpr int  kTargetLen = 4;

    std::string acc;
    acc.reserve(8);
    bool matched = false;

    while (true) {
        const int cx = raw_getc(f);
        if (cx == EOF) break;
        acc.push_back(static_cast<char>(cx));

        const int n = static_cast<int>(acc.size());

        // Check prefix match against "200~".
        if (n <= kTargetLen && strncmp(acc.data(), kTarget, n) == 0) {
            if (n == kTargetLen) {
                matched = true; // full match
                break;
            }
            // Still a prefix — keep reading.
            continue;
        }

        // Not a prefix of "200~".  Keep reading until we hit a CSI
        // final byte (0x40–0x7E) so the full sequence is captured.
        if (cx >= 0x40 && cx <= 0x7E) break;
    }

    if (matched) {
        // ── Bracketed paste start ──────────────────────────────────
        // Slurp everything up to \e[201~ into a temporary buffer,
        // then convert newlines to backslash-continuation sequences
        // and store in g_paste_buf.
        std::string raw;
        raw.reserve(256);
        consume_until(f, "\x1b[201~", raw);

        // Strip a trailing \r or \n (tmux often appends a final \r
        // before \e[201~, which would produce a spurious blank
        // continuation line).
        while (!raw.empty() && (raw.back() == '\r' || raw.back() == '\n'))
            raw.pop_back();

        // Normalise \r\n → \n, then convert each \n to '\\''\n' so
        // soft_newline fires for every pasted newline.
        g_paste_buf.clear();
        g_paste_buf.reserve(raw.size() + 16);
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\r') {
                if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
                g_paste_buf.push_back('\\');
                g_paste_buf.push_back('\n');
            } else if (raw[i] == '\n') {
                g_paste_buf.push_back('\\');
                g_paste_buf.push_back('\n');
            } else {
                g_paste_buf.push_back(raw[i]);
            }
        }
        g_paste_pos = 0;

        // Return the first character of the paste (NUL if empty,
        // which libedit ignores).
        if (g_paste_pos < g_paste_buf.size())
            return static_cast<unsigned char>(g_paste_buf[g_paste_pos++]);
        return 0;
    }

    // Not a bracketed-paste sequence.  Before replaying to libedit,
    // check whether the accumulated bytes look like a CPR (Cursor
    // Position Report): \e[row;colR.  CPR responses are emitted by
    // the terminal in reply to \x1b[6n (DSR) sent by SelectOption's
    // pre_lines adjustment logic.  If they arrive here it means a
    // previous SelectOption call didn't fully drain its CPR response
    // from the input queue.  Returning \e to libedit would corrupt
    // its key FSM (it would wait for a continuation byte and swallow
    // the user's next real keystroke as an escape sequence, causing
    // the prompt to vanish).  Discard silently and loop.
    //
    // A CPR ends with 'R' and contains only digits and ';' after '['.
    // acc already holds everything after "ESC ["; check that it ends
    // with 'R' and contains only digits/semicolons.
    {
        bool looks_like_cpr = !acc.empty() && acc.back() == 'R';
        if (looks_like_cpr) {
            for (size_t ci = 0; ci + 1 < acc.size(); ++ci) {
                const char ch = acc[ci];
                if (!std::isdigit(static_cast<unsigned char>(ch)) && ch != ';') {
                    looks_like_cpr = false;
                    break;
                }
            }
        }
        if (looks_like_cpr) {
            // Silently discard the CPR and ask for the next real byte.
            g_paste_buf.clear();
            g_paste_pos = 0;
            // Tail-call: re-enter bracketed_getc so the next byte is
            // returned normally.  We can't just `continue` from here
            // (we're not in a loop), so recurse once.  Stack depth is
            // bounded because a second CPR in a row is astronomically
            // unlikely and only real input follows.
            return bracketed_getc_impl(f);
        }
    }

    // Not a bracketed-paste sequence and not a CPR — stash ESC '[' +
    // everything we accumulated into g_paste_buf so libedit sees the
    // full sequence.
    g_paste_buf.clear();
    g_paste_buf.push_back('[');
    g_paste_buf.append(acc);
    g_paste_pos = 0;
    return '\x1b';
}

// What libedit actually calls. libedit uses the returned value as one
// wide character, so the bytes of a UTF-8 sequence have to be gathered
// here and returned as a single code point; returned one at a time they
// are not typed at all (see utf8_input.h). Everything above this point
// keeps working in bytes.
extern "C" int bracketed_getc(FILE* f) {
    if (!g_utf8_input) return bracketed_getc_impl(f);
    while (true) {
        const int c = bracketed_getc_impl(f);
        if (c == EOF) {
            g_utf8.Reset();
            return c;
        }
        int codePoint = 0;
        if (g_utf8.Feed(static_cast<unsigned char>(c), codePoint))
            return codePoint;
    }
}

// Make LC_CTYPE a UTF-8 locale, returning whether that succeeded.
//
// Nothing in the process called setlocale(), so libedit ran in the
// POSIX locale: it treated every byte above 0x7F as a Meta command and
// could not have stored the character anyway. libedit reads the
// charset once, in rl_initialize(), so this has to happen first.
//
// Only LC_CTYPE is touched. LC_NUMERIC in particular stays "C", so
// number formatting and parsing elsewhere are unaffected.
static bool enable_utf8_ctype() {
    auto isUtf8 = []() {
        const char* codeset = nl_langinfo(CODESET);
        return codeset != nullptr
            && (strcmp(codeset, "UTF-8") == 0 || strcmp(codeset, "utf8") == 0
                || strcmp(codeset, "UTF8") == 0 || strcmp(codeset, "utf-8") == 0);
    };
    if (setlocale(LC_CTYPE, "") != nullptr && isUtf8()) return true;
    // The environment names no UTF-8 locale (or none at all). The
    // terminal still sends UTF-8, so ask for one by name.
    for (const char* name : {"en_US.UTF-8", "C.UTF-8", "en.UTF-8"}) {
        if (setlocale(LC_CTYPE, name) != nullptr && isUtf8()) return true;
    }
    return false;
}

} // anon namespace

// Soft-newline: accept the current line with a trailing backslash so
// that ReadMessage()'s backslash-continuation logic re-prompts for the
// next line.  Using rl_insert_text("\n") doesn't work because libedit
// treats a \n in the edit buffer as "accept line", not a literal
// newline character — so pressing Ctrl+J or Alt+Enter would just submit
// the message instead of continuing it.  Appending '\\' and then
// calling rl_newline() (accept) achieves real multi-line input without
// any libedit internals hacks.
extern "C" {
static int soft_newline(int /*count*/, int /*key*/) {
	rl_insert_text("\\");   // append trailing backslash
	rl_newline(1, '\n');    // accept the line
	return 0;
}

// Bracketed-paste handler.  Registered as the action for \e[200~ so
// that when the terminal wraps a paste in the bracketed-paste markers
// (\e[200~ ... \e[201~) we receive the whole block atomically instead
// of just the first line.
//
// Strategy:
//   1. Read raw bytes from stdin until the closing marker \e[201~.
//   2. Split on \n.  Strip a trailing empty segment (paste that ended
//      with \n shouldn't add a spurious blank continuation line).
//   3. Transform into the soft-newline wire format: each line except
//      the last gets a trailing backslash appended, then a real \n.
//      This mirrors exactly what soft_newline() produces so
//      ReadMessage()'s backslash-continuation loop assembles the
//      lines correctly without any changes to that function.
//   4. Stuff the transformed bytes into libedit's input queue via
//      rl_stuff_char().  rl_stuff_char() is LIFO, so we push in
//      reverse byte order so the queue drains left-to-right.
//
// Terminal support: \e[?2004h is sent once during init().  Terminals
// that don't support bracketed paste simply ignore that escape and
// never send \e[200~, so users on those terminals experience no
// change from today's behaviour (first-line-only paste).
static int handle_bracketed_paste(int /*count*/, int /*key*/) {
	// Read stdin until we see the closing marker \e[201~ or EOF.
	// We use a simple state machine rather than a circular buffer so
	// that partial marker matches that turn out to be false alarms are
	// correctly re-emitted into `paste`.
	static const char kEnd[] = "\x1b[201~";
	constexpr int kEndLen    = sizeof(kEnd) - 1; // 6 bytes

	std::string paste;
	paste.reserve(256);
	int matched = 0;

	while (matched < kEndLen) {
		char c;
		if (::read(fileno(stdin), &c, 1) <= 0) break; // EOF / error

		if (c == kEnd[matched]) {
			++matched;
		} else {
			// False alarm: flush the partially matched prefix, then
			// re-process `c` from the start of the marker.
			paste.append(kEnd, matched);
			matched = 0;
			if (c == kEnd[0]) {
				matched = 1;
			} else {
				paste += c;
			}
		}
	}

	if (paste.empty()) return 0;

	// Normalise line endings: tmux sends \r (0x0d) for each newline
	// inside the bracketed-paste block (PTY line discipline converts
	// \n → \r before injecting into the inner pane).  Convert \r\n
	// and bare \r to plain \n so the wire-format loop below works
	// uniformly regardless of whether the outer terminal used LF,
	// CR, or CRLF.
	{
		std::string norm;
		norm.reserve(paste.size());
		for (size_t i = 0; i < paste.size(); ++i) {
			if (paste[i] == '\r') {
				if (i + 1 < paste.size() && paste[i + 1] == '\n') ++i;
				norm.push_back('\n');
			} else {
				norm.push_back(paste[i]);
			}
		}
		paste = std::move(norm);
	}

	// Remove a trailing \n — a paste that ends with a newline would
	// otherwise produce a spurious blank continuation line.
	if (!paste.empty() && paste.back() == '\n') paste.pop_back();

	if (paste.empty()) return 0;

	// Build the wire string: each internal \n becomes \\\n so that
	// ReadMessage()'s backslash-continuation loop sees one logical
	// line per readline() call and assembles them in order.
	std::string wire;
	wire.reserve(paste.size() + 16);
	for (char ch : paste) {
		if (ch == '\n') {
			wire += "\\\n"; // backslash-continuation marker
		} else {
			wire += ch;
		}
	}
	// The final line needs no trailing backslash — it terminates
	// the message normally.

	// rl_stuff_char() is LIFO: push in reverse so the queue is
	// consumed left-to-right by readline().
	for (int i = static_cast<int>(wire.size()) - 1; i >= 0; --i) {
		rl_stuff_char(static_cast<unsigned char>(wire[i]));
	}

	// Return without inserting anything into the current edit buffer —
	// readline will re-enter its read loop and drain the stuffed bytes.
	return 0;
}
} // extern "C"

namespace repl {
namespace {

std::string              g_history_file;
std::vector<std::string> g_slash_commands;

// Wrap ANSI escape sequences in \001..\002 so libedit knows to skip
// them when counting visible column width.
std::string wrap_for_readline(const std::string& prompt) {
	std::string out;
	out.reserve(prompt.size() + 16);
	size_t i = 0;
	while (i < prompt.size()) {
		if (prompt[i] == '\x1b' && i + 1 < prompt.size() && prompt[i + 1] == '[') {
			const size_t start = i;
			i += 2;
			while (i < prompt.size() && prompt[i] != 'm' && prompt[i] != 'K') ++i;
			if (i < prompt.size()) ++i; // consume terminator
			out.push_back('\001');
			out.append(prompt.substr(start, i - start));
			out.push_back('\002');
		} else {
			out.push_back(prompt[i++]);
		}
	}
	return out;
}

extern "C" char** slash_completion(const char* text, int start, int /*end*/) {
	// Only complete when the cursor is at the start of the line AND
	// the current word begins with '/'. Otherwise let the default
	// filename completion run so argument completion still works.
	if (start != 0) return nullptr;
	if (!text || text[0] != '/') return nullptr;

	const std::string prefix = text;
	std::vector<std::string> matches;
	for (const auto& cmd : g_slash_commands) {
		if (cmd.size() >= prefix.size()
			&& cmd.compare(0, prefix.size(), prefix) == 0) {
			matches.push_back(cmd);
		}
	}
	if (matches.empty()) return nullptr;

	// The libedit/readline convention: element 0 is the longest
	// common prefix (used as the "replacement" when there's more
	// than one match), elements 1..N are the actual candidates, and
	// the array is NULL-terminated.
	std::string lcp = matches[0];
	for (size_t i = 1; i < matches.size(); ++i) {
		size_t j = 0;
		while (j < lcp.size() && j < matches[i].size() && lcp[j] == matches[i][j]) ++j;
		lcp.resize(j);
	}

	char** result = static_cast<char**>(std::malloc((matches.size() + 2) * sizeof(char*)));
	if (!result) return nullptr;
	result[0] = strdup(lcp.c_str());
	for (size_t i = 0; i < matches.size(); ++i) {
		result[i + 1] = strdup(matches[i].c_str());
	}
	result[matches.size() + 1] = nullptr;
	return result;
}

} // namespace

void Init(const std::string& history_file) {
	g_history_file = history_file;

	// ── CRITICAL: set rl_getc_function BEFORE read_history() ──────────
	//
	// On Haiku's libedit (20230828_3.1) read_history() triggers an
	// internal rl_initialize() call.  rl_initialize() installs our
	// custom getc function via el_set(EL_GETCFN, _getc_function) ONLY
	// when rl_getc_function is already non-NULL at that point.  If
	// read_history() is called first (when rl_getc_function is still
	// NULL), rl_initialize() skips the EL_GETCFN install and all later
	// assignments to rl_getc_function are silently ignored — the
	// bracketed-paste \e[200~...\e[201~ markers leak as "0~" garbage.
	//
	// Setting rl_getc_function here (before read_history) ensures
	// rl_initialize() picks it up.
	//
	// Also: do NOT set rl_event_hook anywhere in this function.
	// Setting rl_event_hook causes libedit to replace EL_GETCFN with
	// a direct ioctl+read path (_rl_event_read_char) that bypasses
	// rl_getc_function entirely.  The edit-buffer clear that used to
	// live in rl_event_hook is handled in raw_getc_or_wake() instead.
	rl_getc_function = bracketed_getc;

	// Also before read_history(), for the same reason: rl_initialize()
	// is where libedit decides whether the charset is UTF-8. When no
	// UTF-8 locale can be had, input stays byte-at-a-time as before.
	g_utf8_input = enable_utf8_ctype();

	if (!g_history_file.empty()) {
		paths::EnsureParentDir(g_history_file);
		read_history(g_history_file.c_str());
	}

	// Snapshot the tty settings right now, before libedit or
	// EscInterruptGuard touch them.  Deinit() restores this as
	// a safety net so the shell always inherits a sane tty.
	if (isatty(fileno(stdin))) {
		if (tcgetattr(fileno(stdin), &g_saved_termios) == 0)
			g_saved_termios_valid = true;
	}

	// Create the self-pipe used by WakeReadMessage() to interrupt the
	// blocking poll() in raw_getc_or_wake().
	if (::pipe(g_wake_pipe) == 0) {
		// Set non-blocking on the write end so the timer thread never stalls.
		::fcntl(g_wake_pipe[1], F_SETFL,
			::fcntl(g_wake_pipe[1], F_GETFL) | O_NONBLOCK);
		// Close-on-exec: children (Bash, Grep, notify, popen, etc.) must
		// not inherit these pipe ends.  If a grandchild exits while holding
		// a copy of g_wake_pipe[0], poll() in raw_getc_or_wake() would see
		// POLLHUP; if it holds g_wake_pipe[1] and we close ours, read()
		// would return EOF — causing readline() to return nullptr and the
		// REPL to exit unexpectedly.
		::fcntl(g_wake_pipe[0], F_SETFD, FD_CLOEXEC);
		::fcntl(g_wake_pipe[1], F_SETFD, FD_CLOEXEC);
	}

	// Save the real tty fd and create a blocking pipe so BlockStdin() can
	// redirect fd 0 to g_block_pipe[0].  A pipe read() blocks when empty,
	// so libedit's internal read(0,...) won't consume tty bytes.
	//
	// Prefer opening /dev/tty directly so we always hold a handle to the
	// controlling terminal even if stdin (fd 0) is later replaced by
	// BlockStdin()'s dup2().  This also works correctly when the process
	// is run inside tmux where dup(stdin) would give the PTY slave fd
	// and BlockStdin() would leave it dangling.  Fall back to dup(stdin)
	// only when /dev/tty cannot be opened (e.g. no controlling terminal).
	if (isatty(fileno(stdin))) {
		g_real_tty_fd = ::open("/dev/tty", O_RDWR | O_CLOEXEC);
		if (g_real_tty_fd < 0)
			g_real_tty_fd = ::dup(fileno(stdin));
		if (g_real_tty_fd >= 0 && !(::fcntl(g_real_tty_fd, F_GETFD) & FD_CLOEXEC))
			::fcntl(g_real_tty_fd, F_SETFD, FD_CLOEXEC);
		// Legacy close-on-exec path kept for the dup() fallback case.
		::pipe(g_block_pipe);
		// Keep write end non-blocking so UnblockStdin() never stalls.
		::fcntl(g_block_pipe[1], F_SETFL,
			::fcntl(g_block_pipe[1], F_GETFL) | O_NONBLOCK);
		// Close-on-exec: same rationale as g_wake_pipe above.  Also
		// prevents stale '\r' bytes (written by UnblockStdin) from being
		// read by a child that inherits the read-end while it is fd 0.
		::fcntl(g_block_pipe[0], F_SETFD, FD_CLOEXEC);
		::fcntl(g_block_pipe[1], F_SETFD, FD_CLOEXEC);
	}

	rl_attempted_completion_function = slash_completion;

	// Install our custom getc function — already set at the top of Init()
	// before read_history() to ensure rl_initialize() picks it up.
	// See the comment above read_history() for the full explanation.

	// Ctrl+J (0x0A) is handled directly in bracketed_getc() by injecting
	// '\' + '\n' — so \n just needs to be plain accept-line here.
	// Do NOT bind \x0a to soft_newline: bracketed_getc already prepends
	// the '\', and soft_newline would add a second one (double backslash).
	rl_add_defun("soft-newline", soft_newline, -1);

	// Alt+Enter sends plain 0x0D in Haiku Terminal — identical to Enter,
	// so it cannot be distinguished and is not bound.
	// Ctrl+J (0x0A) is handled directly in bracketed_getc() instead of
	// via rl_set_key, because Haiku's libedit ignores rl_set_key bindings
	// when a custom rl_getc_function is installed.

	// Shift+Enter — two escape sequences depending on the terminal:
	//
	//   \x1b[13;2u   Kitty keyboard protocol (kitty, WezTerm, foot, Ghostty …)
	//   \x1b[27;2;13~ modifyOtherKeys level 2 (xterm with CSI > 4 ; 2 m)
	//
	// Both are registered unconditionally; they only fire when the
	// terminal actually sends them, so there is no conflict on
	// terminals that don't support either protocol.
	//
	// NOTE: Haiku Terminal does not implement either protocol — it
	// sends plain \r for Shift+Enter, identical to regular Enter,
	// so there is no way to distinguish the two there. Use
	// Ctrl+J or Alt+Enter on Haiku Terminal instead.
	rl_set_key("\x1b[13;2u",    soft_newline, rl_get_keymap()); // Kitty
	rl_set_key("\x1b[27;2;13~", soft_newline, rl_get_keymap()); // modifyOtherKeys

	// Override libedit's word-break character set so only
	// whitespace breaks words. libedit's default set includes
	// `-`, `.`, and a handful of other punctuation marks, which
	// means typing `/remote-control` and hitting Tab caused the
	// completer to see just `control` (after the `-`) as the
	// current word, compute a non-zero `start` position, and
	// fall through to default filename completion. Whitespace-
	// only breaks keep `/remote-control`, `/foo.bar`, and any
	// other hyphen/dot-containing slash command working as a
	// single word for completion purposes.
	static const char* kWordBreaks = " \t\n";
	rl_completer_word_break_characters = const_cast<char*>(kWordBreaks);
	rl_basic_word_break_characters     = const_cast<char*>(kWordBreaks);

	// Bracketed paste mode.  Sending \e[?2004h asks the terminal to
	// wrap each paste event in \e[200~ ... \e[201~.  We bind the
	// opening marker to handle_bracketed_paste(), which reads stdin
	// until the closing marker, transforms internal newlines into
	// backslash-continuation sequences, and stuffs the result back
	// into libedit's input queue.  ReadMessage()'s existing
	// backslash-continuation loop then assembles the lines normally.
	//
	// Terminals that do not support bracketed paste simply ignore
	// \e[?2004h and never emit \e[200~, so this binding is never
	// triggered and behaviour is unchanged from today.
	//
	// Only enable on TTY stdout — in piped / non-interactive sessions
	// there is no terminal to send the enable sequence to, and
	// bracketed paste is meaningless there.
	if (isatty(fileno(stdin))) {
		rl_add_defun("handle-bracketed-paste", handle_bracketed_paste, -1);
		rl_set_key("\x1b[200~", handle_bracketed_paste, rl_get_keymap());
		// Flush any stdio-buffered output (welcome text, status bar)
		// before enabling bracketed paste so the single ::write() below
		// is not interleaved with buffered writes.  Sending \e[?2004h
		// exactly once via an unbuffered write minimises the chance of
		// the terminal emitting a spurious response sequence into stdin
		// before the first readline() call.
		fflush(stdout);
		::write(fileno(stdout), "\x1b[?2004h", 8);
	}
}

void Deinit() {
	// If BlockStdin() redirected fd 0 to the blocking pipe (e.g. the
	// process is exiting while a tool permission menu was showing),
	// restore the real tty as stdin so the shell inherits a sane fd 0.
	if (g_real_tty_fd >= 0 && !isatty(STDIN_FILENO)) {
		::dup2(g_real_tty_fd, STDIN_FILENO);
		g_stdin_blocked.store(false);
	}

	// Disable bracketed paste mode so the terminal is left clean.
	// Mirror the isatty() guard from init() — no-op on non-TTY.
	if (isatty(fileno(stdin))) {
		::write(fileno(stdout), "\x1b[?2004l", 8);
	}

	// Restore the original tty settings saved at Init() time.
	// libedit and EscInterruptGuard both modify termios during normal
	// operation; each is supposed to restore on its own clean exit,
	// but as a belt-and-suspenders safety net we explicitly restore
	// the pre-session state here so the shell always inherits a
	// sane cooked/echo tty regardless of how we exited.
	if (g_saved_termios_valid && isatty(fileno(stdin))) {
		tcsetattr(fileno(stdin), TCSAFLUSH, &g_saved_termios);
		g_saved_termios_valid = false;
	}

	// Drain any bytes the terminal queued in response to our escape
	// sequences (scroll-region setup, bracketed-paste enable, etc.)
	// so the shell doesn't see stale bytes after we exit.
	DrainStaleInput();

	// Close the internal pipe fds so they don't leak into child processes
	// spawned by the shell after we exit.
	if (g_wake_pipe[0] >= 0) { ::close(g_wake_pipe[0]); g_wake_pipe[0] = -1; }
	if (g_wake_pipe[1] >= 0) { ::close(g_wake_pipe[1]); g_wake_pipe[1] = -1; }
	if (g_block_pipe[0] >= 0) { ::close(g_block_pipe[0]); g_block_pipe[0] = -1; }
	if (g_block_pipe[1] >= 0) { ::close(g_block_pipe[1]); g_block_pipe[1] = -1; }
	if (g_real_tty_fd >= 0) { ::close(g_real_tty_fd); g_real_tty_fd = -1; }
}

void SetEditor(const std::string& program) {
	g_editor_pref = program;
}

void SetSlashCommands(const std::vector<std::string>& names) {
	g_slash_commands = names;
	std::sort(g_slash_commands.begin(), g_slash_commands.end());
}

bool ReadLine(const std::string& prompt, std::string& out) {
	// Allow fix_cr_lf_translation() to re-apply on the first
	// bracketed_getc call of each readline() invocation, since libedit
	// resets termios at the start of every readline() call.
	g_cr_lf_fixed = false;
	const std::string wrapped = wrap_for_readline(prompt);
	char* line = readline(wrapped.c_str());
	if (!line) return false;
	out.assign(line);
	std::free(line);
	return true;
}

// Is `program` an executable somewhere on PATH?
static bool program_in_path(const std::string& program)
{
	if (program.empty()) return false;
	// An explicit path is checked directly, not searched for.
	if (program.find('/') != std::string::npos)
		return ::access(program.c_str(), X_OK) == 0;  // flawfinder: ignore (probe only; exec'd without a shell)

	const char* path = ::getenv("PATH");  // flawfinder: ignore (null-checked)
	if (path == nullptr || *path == '\0') return false;

	const std::string paths(path);
	std::size_t start = 0;
	while (start <= paths.size()) {
		const std::size_t colon = paths.find(':', start);
		const std::string dir   = paths.substr(start, colon == std::string::npos
		                                              ? std::string::npos
		                                              : colon - start);
		if (!dir.empty()) {
			const std::string full = dir + "/" + program;
			if (::access(full.c_str(), X_OK) == 0) return true;  // flawfinder: ignore (probe only)
		}
		if (colon == std::string::npos) break;
		start = colon + 1;
	}
	return false;
}

// Which editor Ctrl+G should run.
//
// Order: the "editor" config key, then $VISUAL, then $EDITOR, then the
// first of a short list that is actually installed. The config key wins
// over the environment because it is this app's explicit setting, while
// the environment still works for anyone who has already set it.
//
// The final step probes PATH rather than hardcoding a name: defaulting
// blindly to "nano" meant a machine with neither variable set got nano
// even with vim installed.
static std::string resolve_editor()
{
	if (!g_editor_pref.empty()) {
		if (program_in_path(g_editor_pref)) return g_editor_pref;
		// An explicitly configured editor that is missing is worth
		// saying out loud rather than silently substituting.
		std::cout << tui::Meta("[editor \"" + g_editor_pref
			+ "\" from config not found on PATH]") << "\n";
	}
	for (const char* var : { "VISUAL", "EDITOR" }) {
		const char* v = ::getenv(var);  // flawfinder: ignore (null-checked)
		if (v != nullptr && *v != '\0' && program_in_path(v)) return v;
	}
	for (const char* candidate : { "vim", "nvim", "vi", "nano", "pico", "ee" }) {
		if (program_in_path(candidate)) return candidate;
	}
	return {};
}

// Compose text in $VISUAL / $EDITOR, seeded with `seed`.
//
// Run between readline() calls, where libedit has already restored the
// terminal, so the editor gets a sane tty. The scroll region is
// suspended first: a full-screen editor painting inside a DECSTBM
// region leaves the status frame shredded.
//
// Uses fork/execvp rather than system() so the seed text and filename
// never go near a shell, and so no quoting bug can turn a prompt into
// a command.
static bool compose_in_editor(const std::string& seed, std::string& out)
{
	const std::string editor = resolve_editor();
	if (editor.empty()) return false;

	char templ[] = "/tmp/claude-prompt-XXXXXX";
	const int fd = ::mkstemp(templ);  // flawfinder: ignore (mkstemp is the safe form)
	if (fd < 0) return false;
	if (!seed.empty()) {
		const ssize_t w = ::write(fd, seed.data(), seed.size());
		(void)w;
	}
	::close(fd);

	tui::SuspendScrollRegion();
	fflush(stdout);

	const pid_t pid = ::fork();
	if (pid < 0) {
		::unlink(templ);
		tui::RestoreScrollRegion();
		return false;
	}
	if (pid == 0) {
		// Child: hand the terminal to the editor.
		const char* argv[] = { editor.c_str(), templ, nullptr };
		// Fixed 2-element argv and no shell, so the seed text and the
		// filename cannot be reinterpreted as commands.
		// flawfinder: ignore
		::execvp(editor.c_str(), const_cast<char* const*>(argv));
		::_exit(127);
	}

	int status = 0;
	while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

	tui::RestoreScrollRegion();

	const bool ran = WIFEXITED(status) && WEXITSTATUS(status) != 127;
	std::string text;
	if (ran) {
		std::ifstream f(templ);
		text.assign((std::istreambuf_iterator<char>(f)),
		            std::istreambuf_iterator<char>());
	}
	::unlink(templ);
	if (!ran) return false;

	// Editors habitually append a trailing newline; it is not part of
	// the prompt.
	while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
		text.pop_back();
	out = std::move(text);
	return true;
}

// The assembled-but-unscrubbed read. ReadMessage() wraps this so the// terminal-chatter scrub happens at exactly one place regardless of
// which of the several return paths below produced the line.
static bool ReadMessageRaw(const std::string& prompt,
				  const std::string& ContinuationPrompt,
				  std::string&       out) {
	out.clear();

	std::string first;
	if (!ReadLine(prompt, first)) return false;

	// Fenced block: bare `"""` or `'''` on its own line.
	// The fenced-block mode does not expand the input area — each line
	// is sent as-is inside the fence and the block can be arbitrarily
	// long.  Expanding row-by-row for fenced input would scroll the
	// scroll region off-screen, so we leave the frame unchanged.
	if (first == "\"\"\"" || first == "'''") {
		const std::string fence = first;
		while (true) {
			std::string next;
			// Park the cursor back in the fixed input row so libedit
			// draws the continuation prompt there, not in the scroll region.
			tui::PositionCursorForInput();
			if (!ReadLine(ContinuationPrompt, next)) {
				return !out.empty();
			}
			if (next == fence) return true;
			if (!out.empty()) out.push_back('\n');
			out.append(next);
		}
	}

	// Backslash continuation — each completed line expands the input
	// area upward by one row so the user can see the full prompt.
	if (!first.empty() && first.back() == '\\') {
		first.pop_back();
		out.append(first);
		out.push_back('\n');
		// Expand: show the completed first line above the new input row.
		tui::ExpandInputArea(first);
		while (true) {
			std::string next;
			// Position libedit at the (possibly raised) input row.
			tui::PositionCursorForInput();
			if (!ReadLine(ContinuationPrompt, next)) {
				// EOF during continuation — collapse and return what we have.
				tui::CollapseInputArea();
				return true;
			}
			if (!next.empty() && next.back() == '\\') {
				next.pop_back();
				out.append(next);
				out.push_back('\n');
				// Expand again for the next continuation line.
				tui::ExpandInputArea(next);
				continue;
			}
			// Final line — collapse the expanded area and return.
			out.append(next);
			tui::CollapseInputArea();
			return true;
		}
	}

	out = std::move(first);
	return true;
}

bool ReadMessage(const std::string& prompt,
				  const std::string& ContinuationPrompt,
				  std::string&       out) {
	const bool ok = ReadMessageRaw(prompt, ContinuationPrompt, out);
	if (!ok) return false;

	// Ctrl+G during the line: re-open it in $EDITOR and use the result.
	if (g_editor_requested.exchange(false)) {
		std::string edited;
		if (compose_in_editor(out, edited)) {
			out = std::move(edited);
		} else {
			std::cout << tui::Meta("[editor unavailable - set $EDITOR]")
			          << "\n";
		}
	}
	// A terminal report that raced into the edit buffer mid-line cannot
	// be drained away after the fact, so strip it from the submitted
	// text. Without this the model is handed prompts with "^[[39;1R"
	// wedged into them. See input_sanitize.h.
	bool sawMouse = false;
	std::string cleaned = input_sanitize::StripTerminalReports(out, &sawMouse);
	if (sawMouse) {
		// Mouse tracking should never be on; if a report got through,
		// something enabled it. Turn it back off rather than leave the
		// next keystroke to be eaten as a mouse event too.
		if (isatty(fileno(stdout))) {
			// Disable SGR, any-motion, button-motion and click tracking.
			static const char kMouseOff[] =
				"\x1b[?1006l\x1b[?1003l\x1b[?1002l\x1b[?1000l";
			fflush(stdout);
			const ssize_t w = ::write(fileno(stdout), kMouseOff,
			                          sizeof(kMouseOff) - 1);
			(void)w;
		}
	}
	out = std::move(cleaned);
	return true;
}

void BlockStdin() {
	g_stdin_blocked.store(true);
	// Drain any stale '\r' bytes written by previous UnblockStdin() calls
	// so that libedit's internal read(0,...) can't consume them and return
	// a spurious empty line (which in Haiku's libedit maps to a readline()
	// null return, causing the REPL to exit as if Ctrl+D was pressed).
	if (g_block_pipe[0] >= 0) {
		// Temporarily set O_NONBLOCK on the read end so the drain loop
		// returns immediately on an empty pipe instead of blocking forever.
		// (Only the write end is permanently O_NONBLOCK; the read end is
		// left blocking so raw_getc_or_wake can safely call poll() on it.)
		const int flags = ::fcntl(g_block_pipe[0], F_GETFL);
		::fcntl(g_block_pipe[0], F_SETFL, flags | O_NONBLOCK);
		char discard[64];
		while (::read(g_block_pipe[0], discard, sizeof(discard)) > 0) {}
		::fcntl(g_block_pipe[0], F_SETFL, flags); // restore blocking mode
	}
	// Replace fd 0 with the read end of g_block_pipe so that libedit's
	// internal read(0,...) blocks (empty pipe) instead of consuming bytes
	// from the tty while SelectOption() runs.
	if (g_block_pipe[0] >= 0)
		::dup2(g_block_pipe[0], STDIN_FILENO);
	// Wake any poll() in raw_getc_or_wake that's watching the old fd 0.
	WakeReadMessage();
}

void UnblockStdin() {
	// Restore the real tty as fd 0 before unblocking so libedit's next
	// read comes from the terminal, not the pipe.
	if (g_real_tty_fd >= 0)
		::dup2(g_real_tty_fd, STDIN_FILENO);
	// Flush any tty bytes that arrived while stdin was blocked (e.g. the
	// approval keystroke that SelectOption read directly from g_real_tty_fd).
	if (isatty(STDIN_FILENO))
		tcflush(STDIN_FILENO, TCIFLUSH);
	g_stdin_blocked.store(false);
	// Ask the rl_event_hook to clear libedit's edit buffer on its next call.
	RequestClearEditBuffer();
	// Unblock any libedit read() currently blocking on the pipe by injecting
	// a CR.  The rl_event_hook will clear the edit buffer before libedit
	// processes the CR, so the submitted line will be empty.
	if (g_block_pipe[1] >= 0) {
		const char cr = '\r';
		::write(g_block_pipe[1], &cr, 1);
	}
}

int RealTtyFd() {
	return g_real_tty_fd;
}

void ClearEditBuffer() {
	// Haiku's libedit may not honour rl_getc_function, meaning it reads
	// stdin directly and can capture keystrokes (e.g. the approval digit
	// from a tool menu) into its internal edit buffer.  rl_replace_line("")
	// clears that buffer so those stale bytes don't appear in the next prompt.
	if (!isatty(fileno(stdin))) return;
	rl_replace_line("", 0);
	rl_point = 0;
}

void RequestClearEditBuffer() {
	g_clear_edit_buffer_requested.store(true);
	// Wake the main readline loop so it processes the request promptly.
	WakeReadMessage();
}

bool ConsumeClearEditBufferRequest() {
	return g_clear_edit_buffer_requested.exchange(false);
}

void DrainStaleInput() {
	if (!isatty(fileno(stdin))) return;

	const int fd = fileno(stdin);

	// Flush the kernel tty line-discipline buffer first.  This discards
	// any keystrokes (e.g. an impatient Enter pressed while a tool turn
	// was running) that arrived after UnblockStdin()'s tcflush() but
	// before raw_getc_or_wake() re-armed stdin in poll().  Without this
	// flush those bytes survive into the next readline() call and cause
	// a spurious empty line return — the "double-Enter" symptom.
	::tcflush(fd, TCIFLUSH);

	// Also drain bytes already in the userspace/kernel read buffer (e.g.
	// terminal responses to our init sequences: bracketed-paste enable,
	// DECSTBM, cursor-position reports).  Use non-blocking reads so the
	// drain loop returns immediately once the buffer is empty.
	const int flags = fcntl(fd, F_GETFL, 0);
	if (flags == -1) return;
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) return;

	char discard[64];
	while (::read(fd, discard, sizeof(discard)) > 0)
		; // drain all available bytes

	// Restore blocking mode before handing stdin to readline.
	fcntl(fd, F_SETFL, flags);
}

void RequestAbort() {
	g_abort_requested.store(true);
	WakeReadMessage();
}

bool ConsumeAbort(std::string& parked) {
	if (!g_abort_happened.exchange(false)) return false;
	parked = g_parked_line;
	g_parked_line.clear();
	return true;
}

void SetTurnActive(bool active) {
	g_turn_active.store(active);
}

void Record(const std::string& line) {
	if (line.empty()) return;
	add_history(line.c_str());
	if (!g_history_file.empty()) {
		write_history(g_history_file.c_str());
	}
}

void RemoveLastRecord() {
	if (!isatty(fileno(stdin))) return;
	if (history_length <= 0) return;
	// remove_history() takes a 0-based offset from history_base.
	// The most recent entry is at index history_length - 1.
	HIST_ENTRY* removed = remove_history(history_length - 1);
	if (removed) {
		free(const_cast<char*>(removed->line));
		free(removed->data);
		free(removed);
	}
	// Flush the trimmed history so the removed entry is not
	// re-read on the next session start.
	if (!g_history_file.empty()) {
		write_history(g_history_file.c_str());
	}
}

void RestoreInput(const std::string& text) {
	if (text.empty() || !isatty(fileno(stdin))) return;

	// Replayed through our own getc layer: the bytes are queued here and
	// bracketed_getc() returns them, ahead of anything from the tty, as
	// soon as the next readline() asks for input.
	//
	// rl_stuff_char() cannot do this. In libedit it is not a queue but
	// an immediate insert into the current line, and readline() empties
	// that line as it starts, so text stuffed between two readline()
	// calls was silently discarded and the prompt came back empty.
	std::string wire;
	wire.reserve(text.size() + 8);
	for (const char ch : text) {
		const auto u = static_cast<unsigned char>(ch);
		if (ch == '\n') {
			// The convention a paste uses: a trailing backslash accepts
			// the line and ReadMessage() carries on with a continuation.
			wire += "\\\n";
		} else if (u < 0x20 || u == 0x7f) {
			// Any other control byte would be run as an editing command
			// rather than typed (a tab starts completion).
			wire.push_back(' ');
		} else {
			wire.push_back(ch);
		}
	}

	// Keep anything already waiting to be replayed, in order.
	g_paste_buf.erase(0, g_paste_pos);
	g_paste_pos = 0;
	g_paste_buf += wire;

	// A clear requested during the turn (after a permission menu) was
	// aimed at a line that no longer exists. Left pending, it would
	// fire on the first poll of the next readline() and erase the text
	// just restored.
	g_clear_edit_buffer_requested.store(false);
}

std::string TakePendingInput() {
	std::string out;
	if (!isatty(fileno(stdin))) return out;
	const int fd = fileno(stdin);

	// Between turns the tty is in canonical mode, where typed bytes are
	// not readable until the line is ended. Switch to a non-blocking raw
	// read for the moment it takes to collect them, then put the mode
	// back exactly as it was for libedit to find.
	struct termios saved;
	if (tcgetattr(fd, &saved) != 0) return out;
	struct termios raw = saved;
	raw.c_lflag &= ~(ICANON | ECHO);
	raw.c_cc[VMIN]  = 0;
	raw.c_cc[VTIME] = 0;
	if (tcsetattr(fd, TCSANOW, &raw) != 0) return out;

	// Bounded: this is for a few keystrokes typed in a gap, not for a
	// file pasted into a prompt that was not there.
	constexpr size_t kMaxPending = 8192;
	char buf[256];
	while (out.size() < kMaxPending) {
		struct pollfd pfd;
		pfd.fd      = fd;
		pfd.events  = POLLIN;
		pfd.revents = 0;
		if (::poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) break;
		const ssize_t n = ::read(fd, buf, sizeof(buf));
		if (n <= 0) break;
		out.append(buf, static_cast<size_t>(n));
	}
	if (out.size() >= kMaxPending) ::tcflush(fd, TCIFLUSH);

	tcsetattr(fd, TCSANOW, &saved);
	return out;
}

void WakeReadMessage() {
	if (g_wake_pipe[1] >= 0) {
		const char b = 1;
		const ssize_t n = ::write(g_wake_pipe[1], &b, 1);
		(void)n;
	}
}

} // namespace repl
