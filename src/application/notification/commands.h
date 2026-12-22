#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int64_t     user_id;
    int64_t     ledger_id;
    const char* category;
    const char* severity;
    const char* title;
    const char* content;
    const char* action_url;
    const char* dedup_key;
} notification_emit_cmd_t;

#ifdef __cplusplus
}
#endif
