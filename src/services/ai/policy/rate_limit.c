/**
 * @file rate_limit.c
 * @brief 用户级"每分钟调用频次"限频 LRU 组件实现（机制层，零策略语义）。
 *
 * 环形缓冲：head 指向下一个可写槽位（满表时即淘汰最旧条目）。
 * 职责边界（全局 AI 策略 vs MCP 专属限频）见 rate_limit.h 文件头注释。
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
    size_t          head;  /**< 满表覆写指针：下一个被淘汰的槽位 */
    size_t          count; /**< 已占用槽位数（饱和于 AI_RATE_LIMIT_MAX_USERS） */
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

/* 在 entries 内查找 user_id；命中返回下标，否则返回 SIZE_MAX。须持锁调用。 */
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
                return false; /* 触发限流 */
            }
            if (count) {
                rl->entries[idx].count++;
            }
        } else {
            /* 新的一分钟，重置计数 */
            rl->entries[idx].minute_window = current_minute;
            rl->entries[idx].count = count ? 1 : 0;
        }
        pthread_mutex_unlock(&rl->lock);
        return true;
    }

    /* 未命中：表未填满则追加，已填满则覆写 head 槽位淘汰最旧条目 */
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