#include "common/token_version_cache.h"

#include <pthread.h>
#include <string.h>

/**
 * @file token_version_cache.c
 * @brief 5s → 2s 短期 token_version 缓存（ring 淘汰 + 互斥锁）
 *
 * 语义与抽取前 jwt_middleware.c 中的静态缓存完全一致，仅把 TTL 从 5s 降为 2s：
 * - 命中：user_id 相同、未过期、found==true、版本号相同；
 * - 淘汰：优先复用该用户槽位 → 过期/空槽 → 单调时间哈希槽（被覆盖用户下次回源，不会拿到错误答案）；
 * - 失效：清空该用户槽位，对进程内所有 worker 线程生效。
 */

#define TV_CACHE_TTL_MS 2000
#define TV_CACHE_MAX_USERS 128

struct tv_cache_entry {
    int64_t user_id;
    int     db_version;
    bool    found;
    int64_t expire_mono_ms;
};

static struct tv_cache_entry g_tv_cache[TV_CACHE_MAX_USERS];
static size_t                g_tv_cache_count = 0;
static pthread_mutex_t       g_tv_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

bool
tv_cache_try_get(int64_t user_id, int expected_version, int64_t now_ms)
{
    pthread_mutex_lock(&g_tv_cache_mutex);
    for (size_t i = 0; i < g_tv_cache_count; i++) {
        struct tv_cache_entry* e = &g_tv_cache[i];
        if (e->user_id == user_id && e->expire_mono_ms > now_ms && e->found &&
            expected_version == e->db_version) {
            pthread_mutex_unlock(&g_tv_cache_mutex);
            return true;
        }
    }
    pthread_mutex_unlock(&g_tv_cache_mutex);
    return false;
}

void
tv_cache_put(int64_t user_id, int db_version, bool found, int64_t now_ms)
{
    pthread_mutex_lock(&g_tv_cache_mutex);
    size_t slot = g_tv_cache_count;
    size_t expired_slot = SIZE_MAX;
    for (size_t i = 0; i < g_tv_cache_count; i++) {
        if (g_tv_cache[i].user_id == user_id) {
            slot = i;
            break;
        }
        if (expired_slot == SIZE_MAX &&
            (g_tv_cache[i].user_id <= 0 || g_tv_cache[i].expire_mono_ms <= now_ms)) {
            expired_slot = i;
        }
    }
    if (slot == g_tv_cache_count) {
        if (g_tv_cache_count < TV_CACHE_MAX_USERS) {
            g_tv_cache_count++;
        } else if (expired_slot != SIZE_MAX) {
            slot = expired_slot;
        } else {
            slot = (size_t)(now_ms % TV_CACHE_MAX_USERS);
        }
    }
    struct tv_cache_entry* e = &g_tv_cache[slot];
    e->user_id = user_id;
    e->db_version = db_version;
    e->found = found;
    e->expire_mono_ms = now_ms + TV_CACHE_TTL_MS;
    pthread_mutex_unlock(&g_tv_cache_mutex);
}

void
tv_cache_invalidate(int64_t user_id)
{
    if (user_id <= 0) {
        return;
    }
    pthread_mutex_lock(&g_tv_cache_mutex);
    for (size_t i = 0; i < g_tv_cache_count; i++) {
        if (g_tv_cache[i].user_id == user_id) {
            g_tv_cache[i].user_id = 0;
            g_tv_cache[i].db_version = 0;
            g_tv_cache[i].found = false;
            g_tv_cache[i].expire_mono_ms = 0;
        }
    }
    pthread_mutex_unlock(&g_tv_cache_mutex);
}

void
tv_cache_reset(void)
{
    pthread_mutex_lock(&g_tv_cache_mutex);
    memset(g_tv_cache, 0, sizeof(g_tv_cache));
    g_tv_cache_count = 0;
    pthread_mutex_unlock(&g_tv_cache_mutex);
}
