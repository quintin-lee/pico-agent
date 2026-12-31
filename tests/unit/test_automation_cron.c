/* Unit tests for automation schedule evaluation (cron / interval / once). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "cli/app_server/host/thread_host_priv.h"

int64_t th_cron_next_after(const char* expr, int64_t after_ms, bool* ok);
int64_t th_schedule_next_after(const char* kind, const char* expr, const char* tz,
                               int64_t after_ms, bool* ok);
bool    th_schedule_expr_valid(const char* kind, const char* expr, const char* tz);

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
    return (int64_t)tt * 1000;
}

int
main(void)
{
    bool ok = false;

    /* --- interval --- */
    int64_t base = 1700000000000LL;
    int64_t next = th_schedule_next_after("interval", "600000", "system", base, &ok);
    assert(ok && next == base + 600000);
    assert(th_schedule_expr_valid("interval", "60000", "system"));
    next = th_schedule_next_after("interval", "2592000000", NULL, base, &ok); /* 30 days */
    assert(ok && next == base + 2592000000LL);
    assert(!th_schedule_expr_valid("interval", "59999", NULL)); /* below 1 min */
    assert(!th_schedule_expr_valid("interval", "2592000001", NULL)); /* above 30 days */
    assert(!th_schedule_expr_valid("interval", "abc", NULL));
    assert(!th_schedule_expr_valid("interval", "", NULL));

    /* --- once --- */
    int64_t at = th_schedule_next_after("once", "2026-12-25T09:00:00Z", NULL, base, &ok);
    assert(ok && at > base);
    assert(at == 1798189200000LL);
    int64_t epoch = th_schedule_next_after("once", "1798189200000", "system", base, &ok);
    assert(ok && epoch == 1798189200000LL);
    assert(!th_schedule_expr_valid("once", "not-a-date", NULL));
    assert(!th_schedule_expr_valid("once", "2026-13-40T99:99:99Z", NULL));
    assert(!th_schedule_expr_valid("once", "2026-02-30T09:00:00Z", NULL)); /* calendar overflow */

    /* --- cron parsing rules --- */
    assert(th_schedule_expr_valid("cron", "0 9 * * 1-5", "system"));
    assert(th_schedule_expr_valid("cron", "*/5 * * * *", "system"));
    assert(th_schedule_expr_valid("cron", "1,3,5 0-6/2 * JAN *", "nope") == false);
    assert(th_schedule_expr_valid("cron", "1,3,5 0-6/2 1 1 *", "system"));
    assert(!th_schedule_expr_valid("cron", "* * * *", "system")); /* 4 fields */
    assert(!th_schedule_expr_valid("cron", "61 * * * *", "system")); /* minute out of range */
    assert(!th_schedule_expr_valid("cron", "* 24 * * *", "system")); /* hour out of range */
    assert(!th_schedule_expr_valid("cron", "* * 0 * *", "system")); /* dom out of range */
    assert(!th_schedule_expr_valid("cron", "* * * 13 *", "system")); /* month out of range */
    assert(!th_schedule_expr_valid("cron", "* * * * 7", "system")); /* dow 0-6 only */
    assert(!th_schedule_expr_valid("cron", "0 9 * * MON", "system")); /* names rejected */
    /* IANA timezones are supported since the per-definition tz feature
     * (98776f6); a valid zone with a computable schedule is accepted here,
     * while unknown zones are rejected (covered in test_schedule_cron_units). */
    assert(th_schedule_expr_valid("cron", "0 9 * * *", "America/New_York"));
    assert(!th_schedule_expr_valid("cron", "0 9 * * *", "Not/AZone"));
    assert(!th_schedule_expr_valid("cron", "* * 31 2 *", "system")); /* matches no time */

    /* --- cron next-after semantics --- */
    int64_t after = local_ms(2026, 1, 5, 8, 30, 0); /* Monday 08:30 */
    int64_t tm = th_cron_next_after("0 9 * * 1-5", after, &ok);
    assert(ok);
    time_t t = (time_t)(tm / 1000);
    struct tm lt;
    localtime_r(&t, &lt);
    assert(lt.tm_hour == 9 && lt.tm_min == 0);
    assert(lt.tm_mday == 5);
    assert(lt.tm_mon == 0);

    /* step: every 5 minutes from 08:30 => 08:35 */
    tm = th_cron_next_after("*/5 * * * *", after, &ok);
    assert(ok);
    t = (time_t)(tm / 1000);
    localtime_r(&t, &lt);
    assert(lt.tm_hour == 8 && lt.tm_min == 35);

    /* Friday 10:00 -> next "0 9 * * 1-5" is Monday 09:00 (skip weekend) */
    int64_t friday = local_ms(2026, 1, 9, 10, 0, 0);
    tm = th_cron_next_after("0 9 * * 1-5", friday, &ok);
    assert(ok);
    t = (time_t)(tm / 1000);
    localtime_r(&t, &lt);
    assert(lt.tm_mday == 12 && lt.tm_wday == 1 && lt.tm_hour == 9);

    /* list: minute 15 or 45 */
    tm = th_cron_next_after("15,45 * * * *", after, &ok);
    assert(ok);
    t = (time_t)(tm / 1000);
    localtime_r(&t, &lt);
    assert(lt.tm_min == 45 && lt.tm_hour == 8);

    /* invalid expressions produce ok=false */
    (void)th_cron_next_after("bogus", after, &ok);
    assert(!ok);

    /* --- unknown kinds rejected --- */
    assert(!th_schedule_expr_valid("weekly", "* * * * *", "system"));
    (void)th_schedule_next_after("weekly", "* * * * *", "system", after, &ok);
    assert(!ok);

    /* --- tz unsupported --- */
    (void)th_schedule_next_after("cron", "0 9 * * *", "UTC", after, &ok);
    assert(!ok);

    printf("PASS test_automation_cron\n");
    return 0;
}
