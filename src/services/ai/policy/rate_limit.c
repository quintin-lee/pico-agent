/**
 * @file rate_limit.c
 * @brief User-level 'calls per minute' frequency limiter LRU component implementation (mechanism layer, zero policy semantics).
 *
 * Ring buffer: head points to the next writable slot (on a full table, evicts the oldest entry).
 * Responsibility boundary (global AI policy vs MCP-specific limiter) is documented in rate_limit.h's file header.
 */

#include "services/ai/policy/rate_limit.h"

#include <stdlib.h>
#include <time.h>
#include <pthread.h>

typedef struct {
    int64_t user_id;
    int64_t minute_window;
    int     count;
} rl_user_entry_t;

struct ai_rate_limit_s {
    rl_user_entry_t entries[AI_RATE_LIMIT_MAX_USERS];
    size_t          head;  /**< full-table overwrite pointer: next slot to be evicted */
    size_t          count; /**< number of occupied slots (saturates at AI_RATE_LIMIT_MAX_USERS) */
    pthread_mutex_t lock;
};

ai_rate_limit_t*
ai_rate_limit_new(void)
{
    ai_rate_limit_t* rl = (ai_rate_limit_t*)calloc(1, sizeof(ai_rate_limit_t));
    if (!rl) {
        return NULL;
    }
    pthread_mutex_init(&rl->lock, NULL);
    return rl;
}

void
ai_rate_limit_free(ai_rate_limit_t* rl)
{
    if (!rl) {
        return;
    }
    pthread_mutex_destroy(&rl->lock);
    free(rl);
}

void
ai_rate_limit_reset(ai_rate_limit_t* rl)
{
    if (!rl) {
        return;
    }
    pthread_mutex_lock(&rl->lock);
    rl->count = 0;
    rl->head = 0;
    pthread_mutex_unlock(&rl->lock);
}

/* Look up user_id in entries; returns the index on hit, otherwise SIZE_MAX. Must be called under lock. */
static size_t
rl_find_locked(const ai_rate_limit_t* rl, int64_t user_id)
{
    size_t scan =
        (rl->count < AI_RATE_LIMIT_MAX_USERS) ? rl->count : AI_RATE_LIMIT_MAX_USERS;
    for (size_t i = 0; i < scan; i++) {
        if (rl->entries[i].user_id == user_id) {
            return i;
        }
    }
    return SIZE_MAX;
}

bool
ai_rate_limit_check(ai_rate_limit_t* rl, int64_t user_id, int limit_per_min, bool count)
{
    if (!rl || user_id <= 0 || limit_per_min <= 0) {
        return true;
    }
    int64_t current_minute = (int64_t)time(NULL) / 60;

    pthread_mutex_lock(&rl->lock);
    size_t idx = rl_find_locked(rl, user_id);
    if (idx != SIZE_MAX) {
        if (rl->entries[idx].minute_window == current_minute) {
            if (rl->entries[idx].count >= limit_per_min) {
                pthread_mutex_unlock(&rl->lock);
                return false; /* Trigger rate limiting */
            }
            if (count) {
                rl->entries[idx].count++;
            }
        } else {
            /* New minute, reset counter */
            rl->entries[idx].minute_window = current_minute;
            rl->entries[idx].count = count ? 1 : 0;
        }
        pthread_mutex_unlock(&rl->lock);
        return true;
    }

    /* Miss: append if table not full, otherwise overwrite the head slot to evict the oldest entry */
    if (rl->count < AI_RATE_LIMIT_MAX_USERS) {
        rl->entries[rl->count].user_id = user_id;
        rl->entries[rl->count].minute_window = current_minute;
        rl->entries[rl->count].count = count ? 1 : 0;
        rl->count++;
    } else {
        rl->entries[rl->head].user_id = user_id;
        rl->entries[rl->head].minute_window = current_minute;
        rl->entries[rl->head].count = count ? 1 : 0;
        rl->head = (rl->head + 1) % AI_RATE_LIMIT_MAX_USERS;
    }
    pthread_mutex_unlock(&rl->lock);
    return true;
}