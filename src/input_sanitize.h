#ifndef HAIKU_CLAUDE_CLI_INPUT_SANITIZE_H
#define HAIKU_CLAUDE_CLI_INPUT_SANITIZE_H

#include <string>

// input_sanitize — scrub terminal chatter out of a submitted line.
//
// A terminal answers some of our escape sequences with escape
// sequences of its own: a Cursor Position Report in reply to ESC[6n, a
// mouse report if tracking got enabled, a focus event on tab switch.
// Those replies are supposed to be consumed by the input parser, but
// under a resize storm, an SSH hiccup or a tmux re-attach they can
// arrive while libedit is mid-line and land in the edit buffer as
// literal text. The user then submits a prompt with "^[[39;1R" wedged
// into it, and the model is asked to reason about garbage.
//
// repl::DrainStaleInput() already clears this out *between* prompts.
// This module is the other half: it cleans what is already in the
// line at submit time, when draining is no longer an option.
//
// Deliberately a pure string module with no libedit or terminal
// dependency, so it unit-tests directly.
namespace input_sanitize {

// Remove terminal report sequences from `text`.
//
// Handles, in both the real-ESC form and the "^[" visible form that
// appears once something has stripped the escape byte:
//
//   ESC[<row>;<col>R        Cursor Position Report (DSR/CPR)
//   ESC[<b>;<x>;<y>M / m    SGR mouse press / release
//   ESC[I / ESC[O           focus in / focus out
//   <b>;<x>;<y>M            bare mouse fragment, ESC and [ both lost
//
// The bare mouse form is matched deliberately broadly: a prompt that
// genuinely contains "<0;41;8M" is vanishingly unlikely, whereas a
// stray mouse report is common enough to be worth catching.
//
// When `sawMouse` is non-null it is set to true if any mouse report
// was removed, which is a signal the terminal has mouse tracking on
// when it should not.
std::string StripTerminalReports(const std::string& text,
                                 bool* sawMouse = nullptr);

// True when `text` consists only of whitespace once the terminal
// chatter is gone. A line that was *nothing but* a leaked report must
// not be submitted as an empty turn.
bool IsEffectivelyEmpty(const std::string& text);

} // namespace input_sanitize

#endif // HAIKU_CLAUDE_CLI_INPUT_SANITIZE_H
