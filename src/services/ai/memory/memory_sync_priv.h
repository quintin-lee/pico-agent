#pragma once

#include "common/pool_fwd.h"
#include "services/ai/memory/memory_sync_internal.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MEMORY_SYNC_PRIV_COMPLETION_CAP = 256,
};

void   memory_sync_priv_task_destroy(sync_task_t* t);
bool   memory_sync_priv_inflight_try_acquire(int64_t outbox_id);
void   memory_sync_priv_inflight_release(int64_t outbox_id);
size_t memory_sync_priv_reserved_count(void);
bool   memory_sync_priv_queue_push(sync_task_t* t);
void   memory_sync_priv_apply_completion_to_db(csilk_db_pool_t*         pool,
                                               const sync_completion_t* c);
