/**
 * @file thread_host_automation_cron.c
 * @brief Thin compatibility shims over the shared schedule_cron module.
 *
 * The cron/schedule math moved to src/common/schedule_cron.c so the
 * server-side cloud automation scheduler shares one implementation; the
 * thread-host keeps its historical `th_*` entry points.
 */
#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_automations_internal.h"
#include "common/schedule_cron.h"

int64_t
th_cron_next_after(const char* expr, int64_t after_ms, bool* ok)
{
    return pico_cron_next_after(expr, after_ms, ok);
}

int64_t
th_schedule_next_after(const char* kind, const char* expr, const char* tz,
                       int64_t after_ms, bool* ok)
{
    return pico_schedule_next_after(kind, expr, tz, after_ms, ok);
}

bool
th_schedule_expr_valid(const char* kind, const char* expr, const char* tz)
{
    return pico_schedule_expr_valid(kind, expr, tz, th_automation_now_ms());
}