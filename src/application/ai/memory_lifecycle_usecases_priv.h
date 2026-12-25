#pragma once

#include <stddef.h>
#include <stdio.h>
#include <time.h>

static inline void
memory_lifecycle_usecases_priv_set_err(
    int* out_code, char* out_msg, size_t msg_sz, int code, const char* msg)
{
    if (out_code) {
        *out_code = code;
    }
    if (out_msg && msg_sz > 0) {
        snprintf(out_msg, msg_sz, "%s", msg ? msg : "error");
    }
}

static inline void
memory_lifecycle_usecases_priv_local_today_s(char out[static 32])
{
    time_t    now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    snprintf(out, 32, "%04d-%02d-%02d", tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
}
