/**
 * @file schedule_cron.c
 * @brief Shared schedule math implementation (see schedule_cron.h).
 *
 * Moved verbatim from the thread-host automation scheduler so desktop and
 * server-side cloud automations share one cron implementation.
 */
#include "common/schedule_cron.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    int min;
    int max;
} cron_field_range_t;

static const cron_field_range_t k_cron_ranges[5] = {
    {0, 59}, {0, 23}, {1, 31}, {1, 12}, {0, 6},
};

static bool
cron_parse_uint(const char* s, size_t len, int* out)
{
    if (len == 0 || len > 3) {
        return false;
    }
    int v = 0;
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

static bool
cron_parse_field(const char* spec, size_t len, const cron_field_range_t* range, uint64_t* mask)
{
    *mask = 0;
    if (len == 0) {
        return false;
    }
    const char* p = spec;
    const char* end = spec + len;
    while (p < end) {
        const char* item = p;
        while (p < end && *p != ',') {
            p++;
        }
        size_t ilen = (size_t)(p - item);
        if (ilen == 0) {
            return false;
        }
        char buf[32];
        if (ilen >= sizeof(buf)) {
            return false;
        }
        memcpy(buf, item, ilen);
        buf[ilen] = '\0';
        int step = 1;
        char* slash = strchr(buf, '/');
        if (slash) {
            *slash = '\0';
            if (!cron_parse_uint(slash + 1, strlen(slash + 1), &step) || step <= 0) {
                return false;
            }
        }
        int lo = 0, hi = 0;
        if (strcmp(buf, "*") == 0) {
            lo = range->min;
            hi = range->max;
        } else {
            char* dash = strchr(buf, '-');
            if (dash) {
                *dash = '\0';
                if (!cron_parse_uint(buf, strlen(buf), &lo) ||
                    !cron_parse_uint(dash + 1, strlen(dash + 1), &hi)) {
                    return false;
                }
            } else {
                if (!cron_parse_uint(buf, strlen(buf), &lo)) {
                    return false;
                }
                hi = slash ? range->max : lo;
            }
        }
        if (lo < range->min || hi > range->max || lo > hi) {
            return false;
        }
        for (int v = lo; v <= hi; v += step) {
            *mask |= (uint64_t)1 << v;
        }
        if (p < end && *p == ',') {
            p++;
        }
    }
    return true;
}

static bool
cron_parse5(const char* expr, uint64_t masks[5])
{
    if (!expr || !expr[0]) {
        return false;
    }
    const char* p = expr;
    for (int f = 0; f < 5; f++) {
        while (*p == ' ' || *p == '\t') p++;
        const char* start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (!cron_parse_field(start, (size_t)(p - start), &k_cron_ranges[f], &masks[f])) {
            return false;
        }
    }
    while (*p == ' ' || *p == '\t') p++;
    return *p == '\0';
}

static bool
cron_dow_matches(uint64_t mask, int tm_wday)
{
    /* Support both 0 and 7 for Sunday: field range is 0-6, so only 0..6. */
    return (mask & ((uint64_t)1 << tm_wday)) != 0;
}

static time_t
cron_next_local_midnight(struct tm* d)
{
    /* Advance the calendar date by one day and normalize to local midnight.
     * Adding 86400s to an absolute timestamp is wrong across DST
     * transitions (the day can be 23 or 25 hours), so bump the date
     * fields directly instead. */
    struct tm nd = *d;
    (void)nd.tm_isdst;
    nd.tm_mday += 1;
    nd.tm_hour = 0;
    nd.tm_min = 0;
    nd.tm_sec = 0;
    nd.tm_isdst = -1;
    /* mktime normalizes tm_mday overflow back into the next month/year. */
    return mktime(&nd);
}

/**
 * @brief Core cron search shared by the process-local and IANA-timezone
 *        variants. `to_epoch`/`from_epoch` convert between epoch seconds and
 *        the target zone's broken-down time; `udata` carries the zone id for
 *        the tzset-based converters.
 */
typedef time_t (*cron_to_epoch_fn)(const struct tm*, void* udata);
typedef bool   (*cron_from_epoch_fn)(time_t, struct tm*, void* udata);

typedef struct {
    cron_to_epoch_fn   to_epoch;
    cron_from_epoch_fn from_epoch;
} cron_conv_t;

static time_t
cron_local_to_epoch(const struct tm* tmv, void* udata)
{
    (void)udata;
    struct tm copy = *tmv; /* mktime takes a non-const pointer */
    return mktime(&copy);
}

static bool
cron_local_from_epoch(time_t t, struct tm* out, void* udata)
{
    (void)udata;
    return localtime_r(&t, out) != NULL;
}

static const char* s_cron_tz_current = NULL;

static void
cron_tz_activate(const char* tz)
{
    if (tz && tz[0] && s_cron_tz_current && strcmp(s_cron_tz_current, tz) != 0) {
        unsetenv("TZ");
        s_cron_tz_current = NULL;
    }
    if (tz && tz[0] && (!s_cron_tz_current || strcmp(s_cron_tz_current, tz) != 0)) {
        setenv("TZ", tz, 1);
        tzset();
        s_cron_tz_current = tz;
    }
}

static time_t
cron_tz_to_epoch(const struct tm* tmv, void* udata)
{
    cron_tz_activate((const char*)udata);
    struct tm copy = *tmv; /* mktime takes a non-const pointer */
    return mktime(&copy);
}

static bool
cron_tz_from_epoch(time_t t, struct tm* out, void* udata)
{
    cron_tz_activate((const char*)udata);
    return localtime_r(&t, out) != NULL;
}

static int64_t
cron_next_after_core(const char*        expr,
                     int64_t            after_ms,
                     const cron_conv_t* conv,
                     void*              conv_udata,
                     bool*              ok)
{
    if (ok) *ok = false;
    if (!expr || !expr[0]) {
        return 0;
    }
    uint64_t masks[5];
    if (!cron_parse5(expr, masks)) {
        return 0;
    }
    time_t t = (time_t)((after_ms + 999) / 1000);
    struct tm tmv;
    if (!conv->from_epoch(t, &tmv, conv_udata)) {
        return 0;
    }
    /* Advance to the next whole minute. */
    tmv.tm_sec = 0;
    tmv.tm_min += 1;
    time_t base = conv->to_epoch(&tmv, conv_udata);
    if (base == (time_t)-1) {
        return 0;
    }
    /* Search up to 366 days, minute by minute but skipping by field. */
    for (int day = 0; day < 366; day++) {
        struct tm d;
        if (!conv->from_epoch(base, &d, conv_udata)) {
            return 0;
        }
        if (!cron_dow_matches(masks[4], d.tm_wday) || !(masks[3] & ((uint64_t)1 << (d.tm_mon + 1)))) {
            base = cron_next_local_midnight(&d);
            if (base == (time_t)-1) {
                return 0;
            }
            continue;
        }
        if (!(masks[2] & ((uint64_t)1 << d.tm_mday))) {
            base = cron_next_local_midnight(&d);
            if (base == (time_t)-1) {
                return 0;
            }
            continue;
        }
        for (int h = d.tm_hour; h < 24; h++) {
            if (!(masks[1] & ((uint64_t)1 << h))) {
                continue;
            }
            int mstart = (h == d.tm_hour) ? d.tm_min : 0;
            for (int m = mstart; m < 60; m++) {
                if (!(masks[0] & ((uint64_t)1 << m))) {
                    continue;
                }
                struct tm cand = d;
                cand.tm_hour = h;
                cand.tm_min = m;
                cand.tm_sec = 0;
                cand.tm_isdst = -1;
                time_t ct = conv->to_epoch(&cand, conv_udata);
                if (ct == (time_t)-1) {
                    return 0;
                }
                if (ct * 1000 > after_ms) {
                    if (ok) *ok = true;
                    return (int64_t)ct * 1000;
                }
            }
        }
        base = cron_next_local_midnight(&d);
        if (base == (time_t)-1) {
            return 0;
        }
    }
    return 0;
}

int64_t
pico_cron_next_after(const char* expr, int64_t after_ms, bool* ok)
{
    static const cron_conv_t local_conv = {
        .to_epoch = cron_local_to_epoch,
        .from_epoch = cron_local_from_epoch,
    };
    return cron_next_after_core(expr, after_ms, &local_conv, NULL, ok);
}

int64_t
pico_cron_next_after_tz(const char* expr, int64_t after_ms, const char* tz, bool* ok)
{
    if (!tz || !tz[0] || strcmp(tz, "system") == 0) {
        return pico_cron_next_after(expr, after_ms, ok);
    }
    if (!pico_tz_valid(tz)) {
        return 0;
    }
    static const cron_conv_t tz_conv = {
        .to_epoch = cron_tz_to_epoch,
        .from_epoch = cron_tz_from_epoch,
    };
    return cron_next_after_core(expr, after_ms, &tz_conv, (void*)tz, ok);
}

bool
pico_tz_valid(const char* tz)
{
    if (!tz || !tz[0] || strcmp(tz, "system") == 0) {
        return true;
    }
    /* Bare "UTC" is handled by the system path; glibc cannot distinguish it
     * from an unknown-zone fallback, so it is rejected here on purpose. */
    if (strcmp(tz, "UTC") == 0) {
        return false;
    }
    /* Pathological names (traversal, control characters, absolute paths)
     * are never valid IANA zones. */
    if (strstr(tz, "..") || strchr(tz, '/') == tz || tz[0] == '.' ||
        strlen(tz) >= 64) {
        return false;
    }
    for (const char* p = tz; *p; p++) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f) {
            return false;
        }
    }
    /* Probe the zone by activating it and converting a known instant.
     * glibc silently falls back to the process-local zone for unknown TZ
     * names and still succeeds, so a probe alone cannot detect invalidity:
     * compare against the UTC conversion of the same instant. A real zone
     * whose offset is zero at this instant (e.g. Europe/London in winter)
     * is indistinguishable from the fallback and is accepted — the risk of
     * a false reject outweighs that rare ambiguity. */
    char save[128] = {0};
    const char* prev = getenv("TZ");
    if (prev) {
        snprintf(save, sizeof(save), "%s", prev);
    }
    setenv("TZ", tz, 1);
    tzset();
    time_t probe = 1700000000; /* 2023-11-14T22:13:20Z, a real instant */
    struct tm local_tmv;
    bool ok = localtime_r(&probe, &local_tmv) != NULL;
    if (ok) {
        setenv("TZ", "UTC", 1);
        tzset();
        struct tm utc_tmv;
        ok = gmtime_r(&probe, &utc_tmv) != NULL &&
             (local_tmv.tm_hour != utc_tmv.tm_hour ||
              local_tmv.tm_mday != utc_tmv.tm_mday);
    }
    if (prev) {
        setenv("TZ", prev, 1);
    } else {
        unsetenv("TZ");
    }
    tzset();
    s_cron_tz_current = NULL;
    return ok;
}

int64_t
pico_schedule_next_after(const char* kind, const char* expr, const char* tz,
                         int64_t after_ms, bool* ok)
{
    if (ok) *ok = false;
    if (!kind || !expr || !expr[0]) {
        return 0;
    }
    if (strcmp(kind, "interval") == 0) {
        char* end = NULL;
        long long ms = strtoll(expr, &end, 10);
        if (!end || *end != '\0' || ms < 60000 || ms > 30LL * 24 * 3600 * 1000) {
            return 0;
        }
        if (ok) *ok = true;
        return after_ms + (int64_t)ms;
    }
    if (strcmp(kind, "once") == 0) {
        /* ISO-8601 UTC (YYYY-MM-DDTHH:MM:SSZ) or epoch ms. */
        char* end = NULL;
        long long ms = strtoll(expr, &end, 10);
        if (end && *end == '\0' && ms > 0) {
            if (ok) *ok = true;
            return (int64_t)ms;
        }
        int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
        if (sscanf(expr, "%d-%d-%dT%d:%d:%dZ", &y, &mo, &d, &h, &mi, &s) != 6) {
            return 0;
        }
        if (y < 1970 || y > 9999 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
            h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 59) {
            return 0;
        }
        /* timegm() normalizes its input struct in place, so keep the
         * requested fields for the overflow round-trip check below. */
        int req_year = y - 1900, req_mon = mo - 1, req_mday = d;
        int req_hour = h, req_min = mi;
        struct tm tmv;
        memset(&tmv, 0, sizeof(tmv));
        tmv.tm_year = req_year;
        tmv.tm_mon = req_mon;
        tmv.tm_mday = req_mday;
        tmv.tm_hour = req_hour;
        tmv.tm_min = req_min;
        tmv.tm_sec = s;
        tmv.tm_isdst = 0;
        time_t t = timegm(&tmv);
        if (t == (time_t)-1) {
            return 0;
        }
        /* Reject calendar overflow such as Feb 30. */
        struct tm chk;
        if (!gmtime_r(&t, &chk) || chk.tm_year != req_year ||
            chk.tm_mon != req_mon || chk.tm_mday != req_mday ||
            chk.tm_hour != req_hour || chk.tm_min != req_min ||
            chk.tm_sec != s) {
            return 0;
        }
        if (ok) *ok = true;
        return (int64_t)t * 1000;
    }
    if (strcmp(kind, "cron") == 0) {
        return pico_cron_next_after_tz(expr, after_ms, tz, ok);
    }
    return 0;
}

bool
pico_schedule_expr_valid(const char* kind, const char* expr, const char* tz,
                         int64_t now_ms)
{
    if (!kind || !expr || !expr[0]) {
        return false;
    }
    if (strcmp(kind, "cron") == 0) {
        uint64_t masks[5];
        if (!cron_parse5(expr, masks)) {
            return false;
        }
        bool ok = false;
        (void)pico_cron_next_after_tz(expr, now_ms, tz, &ok);
        return ok;
    }
    bool ok = false;
    (void)pico_schedule_next_after(kind, expr, tz, now_ms, &ok);
    return ok;
}