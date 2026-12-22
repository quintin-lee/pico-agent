#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MF_NOTIFICATION_TITLE_CAP   256
#define MF_NOTIFICATION_CONTENT_CAP 8192

typedef struct {
    int64_t     id;
    int64_t     user_id;
    int64_t     ledger_id;
    char        category[32];
    char        severity[16];
    char        title[MF_NOTIFICATION_TITLE_CAP];
    const char* content;
    char        action_url[256];
    char        dedup_key[128];
    int         is_read;
} mf_notification_t;

#ifdef __cplusplus
}
#endif
