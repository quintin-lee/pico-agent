/**
 * @file test_schedule_cron_units.c
 * @brief Direct unit tests for the shared schedule math
 *        (src/common/schedule_cron.c): 5-field cron next-match, interval and
 *        one-shot kinds, IANA timezone validation. This is the single cron
 *        implementation shared by the thread-host automation scheduler and
 *        the server-side cloud automation scheduler, so semantics regressions
 *        here would desync both schedulers.
 */
#include "common/schedule_cron.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* 2026-12-28 is a Monday. Build a process-local epoch-ms timestamp. */
static int64_t
local_ms(int y, int mo, int d, int h, int mi, int s)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = s;
    t.tm_isdst = -1;
    time_t tt = mktime(&t);
    assert(tt != (time_t)-1);
    return (int64_t)tt * 1000;
}

static void
test_cron_basic(void)
{
    bool ok = false;
    int64_t after = local_ms(2026, 12, 28, 8, 0, 0); /* Monday 08:00 */

    /* Daily at 09:00 -> same day 09:00. */
    int64_t next = pico_cron_next_after("0 9 * * *", after, &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 28, 9, 0, 0));

    /* Already past 09:00 today -> tomorrow 09:00. */
    next = pico_cron_next_after("0 9 * * *", local_ms(2026, 12, 28, 9, 30, 0), &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 29, 9, 0, 0));

    /* Weekdays 09:00 from Monday -> Monday (same day, later). */
    next = pico_cron_next_after("0 9 * * 1-5", after, &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 28, 9, 0, 0));

    /* Weekdays from Saturday -> following Monday. */
    next = pico_cron_next_after("0 9 * * 1-5", local_ms(2026, 12, 26, 12, 0, 0), &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 28, 9, 0, 0));
}

static void
test_cron_steps_and_lists(void)
{
    bool ok = false;
    int64_t after = local_ms(2026, 12, 28, 9, 0, 0);

    /* Every 15 minutes. */
    int64_t next = pico_cron_next_after("*/15 * * * *", after, &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 28, 9, 15, 0));

    /* Minute lists 15,45. */
    next = pico_cron_next_after("15,45 * * * *", after, &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 28, 9, 15, 0));
    next = pico_cron_next_after("15,45 * * * *", local_ms(2026, 12, 28, 9, 20, 0), &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 28, 9, 45, 0));

    /* Ranges with steps: hours 9-17 every 2h, minute 0. */
    next = pico_cron_next_after("0 9-17/2 * * *", after, &ok);
    assert(ok);
    assert(next == local_ms(2026, 12, 28, 11, 0, 0));
}

static void
test_cron_invalid(void)
{
    bool ok = true;
    int64_t after = local_ms(2026, 12, 28, 8, 0, 0);

    assert(pico_cron_next_after("* * *", after, &ok) == 0);
    assert(!ok);
    assert(pico_cron_next_after("60 * * * *", after, &ok) == 0); /* minute 60 invalid */
    assert(pico_cron_next_after("nonsense", after, &ok) == 0);
    assert(pico_cron_next_after(NULL, after, &ok) == 0);
    assert(pico_cron_next_after("", after, &ok) == 0);
}

static void
test_interval_and_once(void)
{
    bool ok = false;
    int64_t now = local_ms(2026, 12, 28, 8, 0, 0);

    /* Interval: next = now + expr_ms. */
    int64_t next = pico_schedule_next_after("interval", "60000", NULL, now, &ok);
    assert(ok);
    assert(next == now + 60000);

    /* Interval below the 60s floor is rejected. */
    assert(pico_schedule_next_after("interval", "30000", NULL, now, &ok) == 0);
    assert(!ok);

    /* Once: ISO-8601 UTC. 2026-12-29T09:00:00Z. */
    next = pico_schedule_next_after("once", "2026-12-29T09:00:00Z", NULL, now, &ok);
    assert(ok);
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = 126; /* 2026 */
    t.tm_mon = 11;
    t.tm_mday = 29;
    t.tm_hour = 9;
    time_t utc = timegm(&t);
    assert(next == (int64_t)utc * 1000);

    /* Once: a past timestamp is still returned verbatim — the fire/skip
     * decision belongs to the caller (the tick loop marks past slots as
     * missed), so the math layer must not silently drop it. Literal epoch
     * values avoid timegm() normalization pitfalls (tm_year is
     * years-since-1900 and timegm mutates its argument in place). */
    next = pico_schedule_next_after("once", "2020-01-01T00:00:00Z", NULL, now, &ok);
    assert(ok);
    assert(next == 1577836800000LL); /* 2020-01-01T00:00:00Z, cross-checked */
    next = pico_schedule_next_after("once", "1700000000000", NULL, now, &ok);
    assert(ok);
    assert(next == 1700000000000LL); /* epoch-ms form passthrough */

    /* Malformed once expressions are rejected. */
    assert(pico_schedule_next_after("once", "yesterday", NULL, now, &ok) == 0);
    assert(!ok);
    assert(pico_schedule_next_after("once", "2026-02-30T00:00:00Z", NULL, now, &ok) == 0);

    /* Unknown kind rejected. */
    assert(pico_schedule_next_after("weekly", "0 9 * * *", NULL, now, &ok) == 0);
}

static void
test_tz_validation(void)
{
    assert(pico_tz_valid(NULL));
    assert(pico_tz_valid(""));
    assert(pico_tz_valid("system"));
    /* Bare "UTC" is intentionally rejected: it is handled by the system
     * path, and glibc cannot distinguish it from an unknown-zone fallback. */
    assert(!pico_tz_valid("UTC"));
    assert(pico_tz_valid("Asia/Shanghai"));
    assert(pico_tz_valid("America/New_York"));
    assert(!pico_tz_valid("Not/AZone"));
    assert(!pico_tz_valid("../../etc"));
}

static void
test_expr_valid(void)
{
    int64_t now = local_ms(2026, 12, 28, 8, 0, 0);
    assert(pico_schedule_expr_valid("cron", "0 9 * * 1-5", NULL, now));
    assert(!pico_schedule_expr_valid("cron", "not a cron", NULL, now));
    assert(pico_schedule_expr_valid("interval", "3600000", NULL, now));
    assert(!pico_schedule_expr_valid("interval", "1", NULL, now));
    assert(pico_schedule_expr_valid("once", "2030-01-01T00:00:00Z", NULL, now));
    assert(!pico_schedule_expr_valid("once", "yesterday", NULL, now));
    assert(!pico_schedule_expr_valid("once", "2026-02-30T00:00:00Z", NULL, now));
}

int
main(void)
{
    test_cron_basic();
    test_cron_steps_and_lists();
    test_cron_invalid();
    test_interval_and_once();
    test_tz_validation();
    test_expr_valid();
    printf("PASS test_schedule_cron_units\n");
    return 0;
}