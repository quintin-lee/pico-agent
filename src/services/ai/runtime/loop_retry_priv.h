/**
 * @file loop_retry_priv.h
 * @brief Internal error-classification helpers shared between loop_retry.c and loop_retry_policy.c.
 */
#pragma once
#include <stdbool.h>

bool loop_retry_priv_is_context_overflow_error_msg(const char* emsg);
bool loop_retry_priv_is_rate_limit_or_overload_msg(const char* emsg);
bool loop_retry_priv_is_non_retryable_runtime_error(const char* emsg);
/**
 * Client-side allocation failure inside the cmodel adapter (CM_ERR_NO_MEMORY,
 * surfaced as the bare status string "NoMemory" — no HTTP status prefix).
 * Distinct from context overflow: the request graph itself could not be built
 * (typically deep-copying the full history under memory pressure), so the
 * retry should SHRINK the history (micro-compact) before trying again.
 */
bool loop_retry_priv_is_client_oom_error_msg(const char* emsg);
