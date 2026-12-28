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
 *        `after_ms` (epoch ms), evaluated in the given IANA timezone.
 *        `tz` NULL/empty/"system" means the process-local timezone.
 *        Returns 0 when the expression is invalid, the timezone is unknown,
 *        or no match exists within 366 days.
 */
int64_t pico_cron_next_after_tz(const char* expr, int64_t after_ms, const char* tz, bool* ok);

/** @brief Process-local variant (kept for the thread-host scheduler). */
int64_t pico_cron_next_after(const char* expr, int64_t after_ms, bool* ok);

/**
 * @brief Next fire time for a schedule definition.
 *        kind: "interval" (expr = ms, 60s..30d), "cron" (5-field),
 *        "once" (ISO-8601 UTC `YYYY-MM-DDTHH:MM:SSZ` or epoch ms).
 *        tz: IANA timezone name for cron (NULL/"system" = process-local);
 *        interval/once ignore it.
 * @return next epoch ms, or 0 when invalid/unsupported; sets *ok on success.
 */
int64_t pico_schedule_next_after(const char* kind, const char* expr, const char* tz,
                                 int64_t after_ms, bool* ok);

/** @brief True when (kind, expr, tz) form a valid, computable schedule. */
bool pico_schedule_expr_valid(const char* kind, const char* expr, const char* tz,
                              int64_t now_ms);

/**
 * @brief True when `tz` is a loadable IANA timezone (or NULL/"system").
 *        Used for API input validation before persisting a definition.
 */
bool pico_tz_valid(const char* tz);

#ifdef __cplusplus
}
#endif