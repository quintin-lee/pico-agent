/**
 * @file loop_retry_priv.h
 * @brief Internal error-classification helpers shared between loop_retry.c and loop_retry_policy.c.
 */
#pragma once
#include <stdbool.h>

bool loop_retry_priv_is_context_overflow_error_msg(const char* emsg);
bool loop_retry_priv_is_rate_limit_or_overload_msg(const char* emsg);
bool loop_retry_priv_is_non_retryable_runtime_error(const char* emsg);
