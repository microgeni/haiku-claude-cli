// Unit tests for the scheduled-job clock — schedule::NextDue and the
// interval vocabulary it shares with agents::ParseSchedule.
//
// The failures these guard:
//
//  1. DRIFT. Without a time of day, a job's interval is measured from its
//     last run, so one late run moves every later run. That is the whole
//     reason Job::atMin exists, and "daily at 09:00" is worthless if a
//     caught-up run at 11:00 silently becomes the new hour.
//  2. A formatter whose output its own parser rejects. FormatEvery(120)
//     is "every 2h", the job dialog pre-fills that string, and
//     ParseSchedule used to return 0 for it — so a job on any interval
//     but hourly or daily could not be saved again.
//  3. Wall-clock slip across a DST change. The hour the user asked for is
//     a LOCAL hour, so the next run is computed on the calendar, not by
//     adding 86400 seconds.
//
// TZ is pinned, because case 3 is only testable in a zone that has DST
// and the result must not depend on the bench's settings.
//
// Build: see the `test-unit` target in the top-level Makefile.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "../../src/agents.h"
#include "../../src/schedule.h"

#include <cstdlib>
#include <ctime>
#include <string>

namespace {

// Europe/Berlin: a zone with DST, so the spring-forward case is real.
struct PinTimezone {
	PinTimezone()
	{
		setenv("TZ", "Europe/Berlin", 1);
		tzset();
	}
};
const PinTimezone sPinned;

// An absolute time from local wall-clock fields.
time_t Local(int year, int month, int day, int hour, int minute)
{
	struct tm t {};
	t.tm_year  = year - 1900;
	t.tm_mon   = month - 1;
	t.tm_mday  = day;
	t.tm_hour  = hour;
	t.tm_min   = minute;
	t.tm_sec   = 0;
	t.tm_isdst = -1;
	return std::mktime(&t);
}

int HourOf(time_t when)
{
	struct tm t {};
	localtime_r(&when, &t);
	return t.tm_hour;
}

int MinuteOf(time_t when)
{
	struct tm t {};
	localtime_r(&when, &t);
	return t.tm_min;
}

// A job that is live and has run once, with no quiet window.
schedule::Job DailyAt(int atMin, time_t lastRun)
{
	schedule::Job j;
	j.title    = "test job";
	j.prompt   = "do the thing";
	j.everyMin = 24 * 60;
	j.atMin    = atMin;
	j.enabled  = true;
	j.created  = lastRun - 24 * 60 * 60;
	j.lastRun  = lastRun;
	return j;
}

} // namespace


TEST_CASE("a time of day only applies to whole-day intervals")
{
	// No time of day: nothing to carry, so any interval is fine.
	CHECK(schedule::AtIsUsableWith(-1, 30));
	CHECK(schedule::AtIsUsableWith(-1, 0));

	CHECK(schedule::AtIsUsableWith(9 * 60, 24 * 60));        // daily
	CHECK(schedule::AtIsUsableWith(9 * 60, 2 * 24 * 60));    // every 2d
	CHECK(schedule::AtIsUsableWith(0,      7 * 24 * 60));    // weekly, 00:00

	// Several runs a day cannot share one hour.
	CHECK_FALSE(schedule::AtIsUsableWith(9 * 60, 12 * 60));
	CHECK_FALSE(schedule::AtIsUsableWith(9 * 60, 60));
	CHECK_FALSE(schedule::AtIsUsableWith(9 * 60, 30));
	// A job with no interval is never due, so there is nothing to pin.
	CHECK_FALSE(schedule::AtIsUsableWith(9 * 60, 0));
	// Out of range: 24:00 is not a time of day.
	CHECK_FALSE(schedule::AtIsUsableWith(24 * 60, 24 * 60));
}


TEST_CASE("a pinned job runs at its hour, on time")
{
	const schedule::Job job = DailyAt(9 * 60, Local(2026, 6, 14, 9, 0));
	const time_t due = schedule::NextDue(job);
	CHECK(due == Local(2026, 6, 15, 9, 0));
}


TEST_CASE("a late run does not move the hour")
{
	// The run that should have gone at 09:00 happened at 11:00 — the app
	// was closed, or quiet hours deferred it. The next one belongs at
	// 09:00 again, NOT at 11:00.
	const schedule::Job pinned = DailyAt(9 * 60, Local(2026, 6, 14, 11, 0));
	const time_t due = schedule::NextDue(pinned);
	CHECK(due == Local(2026, 6, 15, 9, 0));
	CHECK(HourOf(due) == 9);

	// Exactly the drift this exists to stop: the same job without a time
	// of day fires 24h after the late run and keeps the slip forever.
	schedule::Job loose = pinned;
	loose.atMin = -1;
	CHECK(schedule::NextDue(loose) == Local(2026, 6, 15, 11, 0));
}


TEST_CASE("a pinned run is never scheduled twice for one slot")
{
	// A run that happened a few minutes AFTER its slot must not be
	// followed by today's slot again — that would fire twice in one day.
	const schedule::Job job = DailyAt(9 * 60, Local(2026, 6, 14, 9, 4));
	CHECK(schedule::NextDue(job) == Local(2026, 6, 15, 9, 0));
	CHECK(schedule::NextDue(job) > job.lastRun);
}


TEST_CASE("a multi-day interval keeps its hour")
{
	schedule::Job job = DailyAt(30, Local(2026, 6, 1, 0, 30));  // 00:30
	job.everyMin = 3 * 24 * 60;
	CHECK(schedule::NextDue(job) == Local(2026, 6, 4, 0, 30));
	CHECK(MinuteOf(schedule::NextDue(job)) == 30);
}


TEST_CASE("the hour survives a DST change")
{
	// 2026-03-29 is spring-forward in Europe/Berlin (02:00 -> 03:00), so
	// the next 09:00 is 23 hours after the last, not 24. Adding seconds
	// would land at 10:00 and stay an hour late for the rest of the year.
	const schedule::Job job = DailyAt(9 * 60, Local(2026, 3, 28, 9, 0));
	const time_t due = schedule::NextDue(job);
	CHECK(HourOf(due) == 9);
	CHECK(MinuteOf(due) == 0);
	CHECK(due == Local(2026, 3, 29, 9, 0));
	CHECK(due - job.lastRun == 23 * 60 * 60);
}


TEST_CASE("a job that has never run counts from when it was created")
{
	schedule::Job job = DailyAt(9 * 60, 0);
	job.lastRun = 0;
	job.created = Local(2026, 6, 14, 14, 0);   // created in the afternoon
	// One interval on gives the day; the hour gives the moment. Not this
	// morning's 09:00, which has already passed, and not 14:00.
	CHECK(schedule::NextDue(job) == Local(2026, 6, 15, 9, 0));
}


TEST_CASE("a disabled or interval-less job is never due")
{
	schedule::Job job = DailyAt(9 * 60, Local(2026, 6, 14, 9, 0));
	job.enabled = false;
	CHECK(schedule::NextDue(job) == 0);

	job.enabled  = true;
	job.everyMin = 0;
	CHECK(schedule::NextDue(job) == 0);
}


TEST_CASE("quiet hours still defer a pinned run")
{
	// A job pinned to 03:00 inside a 02:00-09:00 quiet window waits for
	// the window to end rather than being lost.
	schedule::Job job = DailyAt(3 * 60, Local(2026, 6, 14, 9, 0));
	job.quietFrom = 2 * 60;
	job.quietTo   = 9 * 60;
	CHECK(schedule::NextDue(job) == Local(2026, 6, 15, 9, 0));
}


TEST_CASE("a pinned job is due after a missed slot")
{
	// The app was shut at 09:00 and opened at 14:00: the run is overdue
	// and must happen now, not be skipped to tomorrow.
	const schedule::Job job = DailyAt(9 * 60, Local(2026, 6, 14, 9, 0));
	CHECK(schedule::IsDue(job, Local(2026, 6, 15, 14, 0)));
	CHECK_FALSE(schedule::IsDue(job, Local(2026, 6, 15, 8, 59)));
}


TEST_CASE("every interval the formatter prints, the parser accepts")
{
	// The round trip the job dialog depends on: it pre-fills its interval
	// field with FormatEvery() and parses what comes back.
	for (int mins : {1, 5, 30, 45, 60, 90, 120, 24 * 60, 2 * 24 * 60,
	                 3 * 24 * 60, 7 * 24 * 60}) {
		const std::string printed = schedule::FormatEvery(mins);
		CAPTURE(printed);
		CHECK(agents::ParseSchedule(printed) == mins);
	}
}


TEST_CASE("the interval vocabulary")
{
	CHECK(agents::ParseSchedule("30m")    == 30);
	CHECK(agents::ParseSchedule("2h")     == 120);
	CHECK(agents::ParseSchedule("2d")     == 2 * 24 * 60);
	CHECK(agents::ParseSchedule("hourly") == 60);
	CHECK(agents::ParseSchedule("daily")  == 24 * 60);
	CHECK(agents::ParseSchedule("weekly") == 7 * 24 * 60);
	CHECK(agents::ParseSchedule("every 2h") == 120);
	CHECK(agents::ParseSchedule("off")    == 0);
	CHECK(agents::ParseSchedule("")       == 0);
	CHECK(agents::ParseSchedule("tuesday") == 0);
	// Clamped to the ceiling rather than read as "never".
	CHECK(agents::ParseSchedule("400h") == 7 * 24 * 60);
}


TEST_CASE("a cadence reads as one phrase")
{
	schedule::Job job = DailyAt(9 * 60, Local(2026, 6, 14, 9, 0));
	CHECK(schedule::FormatCadence(job) == "daily at 09:00");

	job.everyMin = 2 * 24 * 60;
	CHECK(schedule::FormatCadence(job) == "every 2d at 09:00");

	// No time of day, and a time of day the interval cannot carry, both
	// read as the bare interval — never as a half-truth.
	job.atMin = -1;
	CHECK(schedule::FormatCadence(job) == "every 2d");
	job.atMin    = 9 * 60;
	job.everyMin = 30;
	CHECK(schedule::FormatCadence(job) == "every 30m");
}


TEST_CASE("times of day parse and print")
{
	int m = -1;
	CHECK(schedule::ParseTimeOfDay("09:00", m));
	CHECK(m == 9 * 60);
	CHECK(schedule::ParseTimeOfDay("9", m));
	CHECK(m == 9 * 60);
	CHECK(schedule::ParseTimeOfDay("23:59", m));
	CHECK(m == 23 * 60 + 59);
	CHECK_FALSE(schedule::ParseTimeOfDay("", m));
	CHECK_FALSE(schedule::ParseTimeOfDay("none", m));
	CHECK_FALSE(schedule::ParseTimeOfDay("24:00", m));
	CHECK_FALSE(schedule::ParseTimeOfDay("nine", m));

	CHECK(schedule::FormatTimeOfDay(9 * 60) == "09:00");
	CHECK(schedule::FormatTimeOfDay(0) == "00:00");
	CHECK(schedule::FormatTimeOfDay(-1).empty());
}
