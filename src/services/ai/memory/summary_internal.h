#pragma once
#include "services/ai/memory/summary.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SUMMARY_HISTORY_LIMIT 50
#define SUMMARY_MAX_OUTPUT_TOKENS 2048
#define SUMMARY_TOPIC_MAX_OUTPUT_TOKENS 320
#define SUMMARY_TOPIC_MIN_MESSAGES 8
#define SUMMARY_TOPIC_THROTTLE_CAP 128
#define SUMMARY_TOPIC_COOLDOWN_SEC 300
#define SUMMARY_INFLIGHT_SLOTS 256
#define SUMMARY_TRIGGER_RATIO 0.8
#define SUMMARY_PENDING_SLOTS 64
#define SUMMARY_QUEUE_CAP 64

typedef struct {
    int64_t user_id;
    int64_t session_id;
    int64_t ledger_id;
    bool    is_topic;
    char    dname[16];
    char    api_key[512];
    char    base_url[512];
    char    model[128];
    int     has_key;
    size_t  inflight_idx;
    char*   user_prompt;
} summary_task_t;

bool   ai_summary_internal_pool_ready(void);
size_t ai_summary_internal_inflight_acquire(int64_t session_id, int* found_existing);
void   ai_summary_internal_inflight_release(size_t idx);
void   ai_summary_internal_task_destroy(summary_task_t* task);
bool   ai_summary_internal_queue_push(summary_task_t* task);
void   ai_summary_internal_reset_topic_throttle(void);
