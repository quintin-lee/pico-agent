#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file schedule_cron.h
 * @brief Shared schedule math (5-field cron, interval, one-shot ISO-8601).
 *
 * Single implementation shared by the thread-host automation scheduler and
 * the server-side cloud automation scheduler so the two never diverge on
 * cron semantics. Cron fields: minute hour day-of-month month day-of-week;
 * supported syntax: '*', integer, comma lists, ranges (a-b), steps (n, a-b/n).
 * Names (JAN/MON) are intentionally rejected. All evaluations use the
 * process-local timezone (cron/interval) or UTC (one-shot).
 */

/**
 * @brief Next local-time match of a 5-field cron expression strictly after
 *        `after_ms` (epoch ms). Returns 0 when the expression is invalid or
 *        no match exists within 366 days.
 */
int64_t pico_cron_next_after(const char* expr, int64_t after_ms, bool* ok);

/**
 * @brief Next fire time for a schedule definition.
 *        kind: "interval" (expr = ms, 60s..30d), "cron" (5-field),
 *        "once" (ISO-8601 UTC `YYYY-MM-DDTHH:MM:SSZ` or epoch ms).
 *        tz: NULL/"system" supported; anything else is rejected (returns 0).
 * @return next epoch ms, or 0 when invalid/unsupported; sets *ok on success.
 */
int64_t pico_schedule_next_after(const char* kind, const char* expr, const char* tz,
                                 int64_t after_ms, bool* ok);

/** @brief True when (kind, expr, tz) form a valid, computable schedule. */
bool pico_schedule_expr_valid(const char* kind, const char* expr, const char* tz,
                              int64_t now_ms);

#ifdef __cplusplus
}
#endif