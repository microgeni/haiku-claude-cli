// glyph_width_probe — measure how many columns Haiku's Terminal
// *actually* advances for each tool glyph, and compare that against
// md::DisplayCols(), the width oracle the whole TUI relies on.
//
//   make glyph-probe && ./build/glyph-probe
//
// Must be run from a real terminal: it works by printing one glyph at
// column 1 and then asking the terminal where the cursor ended up
// (ESC[6n → ESC[row;colR, the Cursor Position Report). That is the
// only trustworthy measurement — font fallback, emoji presentation and
// the terminal's own wcwidth all feed into the real advance, and none
// of them can be inferred from the codepoint alone.
//
// A MISMATCH row means md::DisplayCols and the terminal disagree about
// that glyph. Anything the CLI right-aligns using DisplayCols (the
// status bar, markdown table borders) will drift by the difference.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <termios.h>
#include <unistd.h>
#include <vector>

#include "../../src/md_text.h"

namespace {

termios g_saved {};
bool    g_rawActive = false;

// Raw mode so the CPR reply can be read byte by byte without the line
// discipline swallowing it or echoing it into the transcript.
bool EnterRaw()
{
	if (tcgetattr(STDIN_FILENO, &g_saved) != 0) return false;
	termios raw = g_saved;
	raw.c_lflag &= ~(ICANON | ECHO);
	raw.c_cc[VMIN]  = 0;
	raw.c_cc[VTIME] = 2; // 200 ms, so a terminal that never replies cannot hang us
	if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) return false;
	g_rawActive = true;
	return true;
}

void LeaveRaw()
{
	if (g_rawActive) tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
	g_rawActive = false;
}

// Ask the terminal for the cursor column (1-based). Returns -1 if it
// does not answer in time.
int CursorColumn()
{
	std::fputs("\x1b[6n", stdout);
	std::fflush(stdout);

	// Reply is ESC [ rows ; cols R.
	std::string reply;
	for (int i = 0; i < 32; ++i) {
		char ch = 0;
		const ssize_t n = read(STDIN_FILENO, &ch, 1);
		if (n <= 0) break;
		reply += ch;
		if (ch == 'R') break;
	}
	const auto semi = reply.rfind(';');
	const auto end  = reply.rfind('R');
	if (semi == std::string::npos || end == std::string::npos || end <= semi)
		return -1;
	return std::atoi(reply.substr(semi + 1, end - semi - 1).c_str());
}

// Print `glyph` at column 1 and report how many columns it consumed.
int MeasureAdvance(const std::string& glyph)
{
	std::fputs("\r", stdout);           // column 1
	std::fputs(glyph.c_str(), stdout);
	const int col = CursorColumn();
	std::fputs("\r   \r", stdout);      // wipe the probe glyph
	std::fflush(stdout);
	return col < 0 ? -1 : col - 1;
}

struct Glyph { const char* utf8; const char* name; };

} // namespace

int main()
{
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
		std::cerr << "glyph-probe must be run from a real terminal "
		             "(it needs to query the cursor position).\n";
		return 2;
	}

	const std::vector<Glyph> glyphs = {
		// ── the set cli_layout actually uses ──
		{ "\xE2\x96\xA4", "U+25A4  lined sq   Read"      },
		{ "\xE2\x9C\x8E", "U+270E  pencil     Write/Edit"},
		{ "$",            "U+0024  dollar     Bash"      },
		{ "\xE2\x97\x87", "U+25C7  diamond    Glob"      },
		{ "\xE2\x97\x8B", "U+25CB  circle     Grep"      },
		{ "\xE2\x97\x8E", "U+25CE  bullseye   Query"     },
		{ "\xE2\x8A\x95", "U+2295  circ plus  WebFetch"  },
		{ "\xE2\x96\xB6", "U+25B6  play       Task"      },
		{ "\xE2\x96\xB7", "U+25B7  play open  TaskStatus"},
		{ "\xE2\x9C\xA6", "U+2726  star       Skill"     },
		{ "\xE2\x9C\x93", "U+2713  check      Todo"      },
		{ "\xE2\x97\x89", "U+25C9  fisheye    ReadAttr"  },
		{ "\xE2\x80\xB9", "U+2039  quote-left Ask"       },
		{ "\xE2\x96\xAA", "U+25AA  small sq   Assign"    },
		{ "\xE2\x96\xA6", "U+25A6  filled sq  Report"    },
		{ "\xE2\x97\x8F", "U+25CF  disc       fallback"  },
		{ "\xC3\x97",     "U+00D7  multiply   failure"   },
		// ── chrome used elsewhere in the grammar ──
		{ "\xE2\x9D\xAF", "U+276F  chevron    prompt"    },
		{ "\xE2\x9C\xB3", "U+2733  asterisk   brand"     },
		{ "\xE2\x88\xB4", "U+2234  therefore  thought"   },
		{ "\xE2\x94\x80", "U+2500  hline      rule"      },
		{ "\xE2\x94\x82", "U+2502  vline      gutter"    },
		{ "\xC2\xB7",     "U+00B7  middot     separator" },
		{ "\xE2\x80\xA6", "U+2026  ellipsis   elision"   },
		// ── spare single-column candidates, if any above are blank ──
		{ "\xE2\x96\xA0", "U+25A0  black sq   spare"     },
		{ "\xE2\x96\xA1", "U+25A1  white sq   spare"     },
		{ "\xE2\x96\xA3", "U+25A3  sq in sq   spare"     },
		{ "\xE2\x96\xB8", "U+25B8  tri right  spare"     },
		{ "\xE2\x97\x86", "U+25C6  blk diamnd spare"     },
		{ "\xE2\x9C\x8D", "U+270D  writing    spare"     },
		{ "\xE2\x9C\x8F", "U+270F  pencil2    spare"     },
		{ "\xE2\x9C\x9A", "U+271A  heavy plus spare"     },
		{ "\xE2\x9C\xB1", "U+2731  heavy ast  spare"     },
		{ "\xE2\x98\x91", "U+2611  ballot box spare"     },
		{ "\xE2\x9A\x99", "U+2699  gear       spare"     },
		{ "\xE2\x9A\x91", "U+2691  flag       spare"     },
		{ "\xE2\x89\xA1", "U+2261  identical  spare"     },
		{ "\xE2\x86\x92", "U+2192  arrow rt   spare"     },
		// ── failure-mark candidates (U+2717 rendered badly) ──
		{ "\xE2\x9C\x95", "U+2715  multi X    fail-alt" },
		{ "\xE2\x9C\x96", "U+2716  heavy X    fail-alt" },
		{ "\xE2\x8A\x97", "U+2297  circ times fail-alt" },
		{ "\xE2\x9C\x98", "U+2718  heavy ball fail-alt" },
		{ "!",            "U+0021  bang       fail-alt" },
		// ── astral-plane emoji: expected BLANK on Haiku ──
		{ "\xF0\x9F\x93\x96", "U+1F4D6 book      emoji"  },
		{ "\xF0\x9F\x92\xBB", "U+1F4BB laptop    emoji"  },
		{ "\xF0\x9F\x94\xA7", "U+1F527 wrench    emoji"  },
	};

	if (!EnterRaw()) {
		std::cerr << "could not put the terminal into raw mode\n";
		return 2;
	}

	// Prime the CPR path. The very first query races terminal startup
	// and often goes unanswered, which previously cost the first two
	// glyphs in the table their measurement.
	for (int i = 0; i < 3; ++i) MeasureAdvance("x");

	struct Result { std::string name; std::string glyph; int actual; int predicted; };
	std::vector<Result> results;
	bool anyUnanswered = false;

	for (const auto& g : glyphs) {
		const int actual    = MeasureAdvance(g.utf8);
		const int predicted = static_cast<int>(md::DisplayCols(g.utf8));
		if (actual < 0) anyUnanswered = true;
		results.push_back({ g.name, g.utf8, actual, predicted });
	}

	LeaveRaw();

	std::cout << "\nThe 'shown' column is the point: if a cell looks EMPTY, this\n"
	             "terminal has no glyph for that codepoint and it must not be used.\n\n"
	             "glyph                        shown  DisplayCols  terminal  verdict\n"
	             "---------------------------  -----  -----------  --------  --------\n";
	int mismatches = 0;
	for (const auto& r : results) {
		std::string verdict;
		if (r.actual < 0) {
			verdict = "no reply";
		} else if (r.actual == r.predicted) {
			verdict = "ok";
		} else {
			verdict = "MISMATCH";
			++mismatches;
		}
		std::printf("%-27s  [%s]%*s  %11d  %8s  %s\n",
		            r.name.c_str(), r.glyph.c_str(),
		            r.predicted >= 2 ? 1 : 2, "",
		            r.predicted,
		            r.actual < 0 ? "?" : std::to_string(r.actual).c_str(),
		            verdict.c_str());
	}

	std::cout << "\n";
	if (anyUnanswered)
		std::cout << "Some glyphs got no CPR reply - rerun in Haiku's Terminal.\n";
	if (mismatches == 0) {
		std::cout << "All glyphs agree with md::DisplayCols. Alignment can be\n"
		             "computed from DisplayCols, and Phase 2's status bar is safe.\n";
	} else {
		std::cout << mismatches << " glyph(s) disagree with md::DisplayCols.\n"
		             "The 'terminal' column is the truth; tool-row padding and the\n"
		             "status bar must be built from measured widths, or restricted\n"
		             "to glyphs where the two agree.\n";
	}

	// The rendering check, which no measurement can answer: a codepoint
	// the font lacks still advances the cursor, it just draws nothing.
	// Numbering the slots means this survives being *described* rather
	// than pasted - copying the output strips non-ASCII in some
	// clipboards, which makes a pasted table useless for this question.
	std::cout << "\n== RENDERING CHECK: 17 slots, each should show a shape ==\n\n";
	for (size_t i = 0; i < 17 && i < glyphs.size(); ++i)
		std::printf("%2zu:[%s] ", i + 1, glyphs[i].utf8);

	// Slot 17 is the failure mark. U+2717 rendered badly on Haiku, so
	// offer lettered alternates to pick from in the same run.
	std::cout << "\n\n== FAILURE-MARK ALTERNATES (slot 17 candidates) ==\n\n";
	const char* letters = "ABCDE";
	for (size_t i = 0; i < 5; ++i) {
		const size_t idx = glyphs.size() - 8 + i; // the five fail-alt rows
		if (idx < glyphs.size())
			std::printf(" %c:[%s] ", letters[i], glyphs[idx].utf8);
	}
	std::cout << "\n\nAny slot showing blank, a box or a '?' names a glyph this\n"
	             "terminal cannot draw. Report the SLOT NUMBERS / LETTERS, not a\n"
	             "paste - some clipboards strip non-ASCII.\n";
	return 0;
}
