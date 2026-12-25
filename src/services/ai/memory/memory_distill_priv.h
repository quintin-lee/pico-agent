#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int64_t user_id;
    int64_t session_id;
    char    dname[16];
    char    api_key[512];
    char    base_url[512];
    char    model[128];
    char*   user_prompt;
} memory_distill_task_t;

bool memory_distill_priv_pool_ready(void);
bool memory_distill_priv_inflight_acquire(int64_t session_id);
void memory_distill_priv_inflight_release(int64_t session_id);
void memory_distill_priv_task_destroy(memory_distill_task_t* t);
bool memory_distill_priv_queue_push(memory_distill_task_t* t);
