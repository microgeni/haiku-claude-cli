#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>

#include "../../src/input_sanitize.h"

using input_sanitize::IsEffectivelyEmpty;
using input_sanitize::StripTerminalReports;

TEST_CASE("a cursor position report is removed")
{
	CHECK(StripTerminalReports("hello\x1b[39;1Rworld") == "helloworld");
	CHECK(StripTerminalReports("\x1b[1;1R")            == "");
	// The visible form, after something ate the escape byte.
	CHECK(StripTerminalReports("hello^[[39;1Rworld")   == "helloworld");
}

TEST_CASE("SGR mouse reports are removed, and reported")
{
	bool mouse = false;
	CHECK(StripTerminalReports("a\x1b[<0;41;8Mb", &mouse) == "ab");
	CHECK(mouse);

	mouse = false;
	CHECK(StripTerminalReports("a\x1b[<0;41;8mb", &mouse) == "ab");
	CHECK(mouse);

	// Bare fragment with ESC and '[' both lost.
	mouse = false;
	CHECK(StripTerminalReports("a<0;41;8Mb", &mouse) == "ab");
	CHECK(mouse);

	// A CPR is not a mouse report.
	mouse = false;
	CHECK(StripTerminalReports("a\x1b[9;9Rb", &mouse) == "ab");
	CHECK_FALSE(mouse);
}

TEST_CASE("focus events are removed")
{
	CHECK(StripTerminalReports("a\x1b[Ib") == "ab");
	CHECK(StripTerminalReports("a\x1b[Ob") == "ab");
}

TEST_CASE("several reports in one line all go")
{
	CHECK(StripTerminalReports("\x1b[2;3Rfix \x1b[<0;1;1Mthe \x1b[9;9Rbug")
	      == "fix the bug");
}

// The scrubber runs on every submitted line, so a false positive
// silently corrupts a legitimate prompt. These are the cases that
// decide whether the matching is too eager.
TEST_CASE("ordinary prose and code are left completely alone")
{
	const char* untouched[] = {
		"explain this code",
		"why does a[i] = b[j] fail?",
		"the range is 1;2 and 3;4",
		"if (x < 3 && y > 4) return;",
		"template<class T> void f(T);",
		"sed -i 's/a/b/' file.cpp",
		"compare 10;20;30M of RAM",   // no leading '<', so not a report
		"a < b ; c > d",
		"use \x1b[1m for bold",       // an SGR colour code is not a report
		"grep -n 'R' src/*.cpp",
		"",
	};
	for (const char* s : untouched)
		CHECK_MESSAGE(StripTerminalReports(s) == s, "mangled: " << s);
}

TEST_CASE("a partial or malformed sequence is not treated as a report")
{
	// No terminator.
	CHECK(StripTerminalReports("\x1b[39;1") == "\x1b[39;1");
	// Too few fields for a mouse report.
	CHECK(StripTerminalReports("<0;41M")    == "<0;41M");
	// A single field is not a CPR.
	CHECK(StripTerminalReports("\x1b[39R")  == "\x1b[39R");
}

TEST_CASE("a line that was nothing but chatter counts as empty")
{
	CHECK(IsEffectivelyEmpty("\x1b[39;1R"));
	CHECK(IsEffectivelyEmpty("  \x1b[39;1R \t "));
	CHECK(IsEffectivelyEmpty(""));
	CHECK(IsEffectivelyEmpty("   "));
	// Real input is not empty, with or without chatter attached.
	CHECK_FALSE(IsEffectivelyEmpty("hi"));
	CHECK_FALSE(IsEffectivelyEmpty("\x1b[39;1Rhi"));
}
