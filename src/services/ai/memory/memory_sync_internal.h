#pragma once

#include "common/ai_config.h"
#include "services/ai/memory/embedding_client.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int64_t                 outbox_id;
    int64_t                 user_id;
    int64_t                 memory_id;
    char                    op[24];
    char*                   payload_json;
    ai_vector_config_t      vcfg;
    ai_embedding_endpoint_t ep;
} sync_task_t;

typedef struct {
    bool    used;
    int64_t outbox_id;
    int64_t memory_id;
    char    op[24];
    bool    success;
    char    model[128];
    int     dim;
    char    error_msg[256];
} sync_completion_t;

bool ai_memory_sync_tasks_batch_compatible(const sync_task_t* a, const sync_task_t* b);

void ai_memory_sync_execute_upsert_batch(sync_task_t* const* batch,
                                         size_t              count,
                                         sync_completion_t*  out_comps);
