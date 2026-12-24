#include "services/ai/coding/lsp/coding_lsp_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool                 occupied;
    int                  active_users;
    bool                 stale;
    char                 workspace_root[PATH_MAX];
    char                 server_key[32];
    coding_lsp_client_t* client;
    int64_t              last_used_ms;
} lsp_pool_slot_t;

typedef struct {
    bool    occupied;
    char    workspace_root[PATH_MAX];
    char    server_key[32];
    int64_t retry_after_ms;
} lsp_backoff_entry_t;

static pthread_mutex_t          g_cfg_mu = PTHREAD_MUTEX_INITIALIZER;
static bool                     g_cfg_inited = false;
static coding_lsp_runtime_cfg_t g_cfg;

static pthread_mutex_t     g_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static lsp_pool_slot_t     g_pool[CODING_LSP_POOL_CAP];
static lsp_backoff_entry_t g_backoff[CODING_LSP_BACKOFF_CAP];

void
coding_lsp_runtime_cfg_default(coding_lsp_runtime_cfg_t* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled = true;
    out->timeout_ms = 5000;
    out->idle_ttl_sec = 600;
    out->max_servers = 4;
    out->auto_diagnostics_on_patch = true;
    out->sandbox_enabled = true;
    out->allow_custom_commands = true;
}

static void
ensure_cfg_inited_locked(void)
{
    if (!g_cfg_inited) {
        coding_lsp_runtime_cfg_default(&g_cfg);
        g_cfg_inited = true;
    }
}

void
coding_lsp_set_runtime_config(const coding_lsp_runtime_cfg_t* cfg)
{
    bool disable = false;
    pthread_mutex_lock(&g_cfg_mu);
    if (cfg) {
        g_cfg = *cfg;
        if (g_cfg.timeout_ms < 200) g_cfg.timeout_ms = 200;
        if (g_cfg.timeout_ms > 60000) g_cfg.timeout_ms = 60000;
        if (g_cfg.idle_ttl_sec < 10) g_cfg.idle_ttl_sec = 10;
        if (g_cfg.idle_ttl_sec > 3600) g_cfg.idle_ttl_sec = 3600;
        if (g_cfg.max_servers < 1) g_cfg.max_servers = 1;
        if (g_cfg.max_servers > CODING_LSP_POOL_CAP) g_cfg.max_servers = CODING_LSP_POOL_CAP;
        g_cfg_inited = true;
        disable = !g_cfg.enabled;
    } else {
        coding_lsp_runtime_cfg_default(&g_cfg);
        g_cfg_inited = true;
    }
    pthread_mutex_unlock(&g_cfg_mu);
    if (disable) (void)coding_lsp_pool_shutdown();
}

void
coding_lsp_get_runtime_config(coding_lsp_runtime_cfg_t* out)
{
    if (!out) return;
    pthread_mutex_lock(&g_cfg_mu);
    ensure_cfg_inited_locked();
    *out = g_cfg;
    pthread_mutex_unlock(&g_cfg_mu);
}

void
coding_lsp_set_enabled(bool enabled)
{
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);
    cfg.enabled = enabled;
    coding_lsp_set_runtime_config(&cfg);
}

bool
coding_lsp_is_enabled(void)
{
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);
    return cfg.enabled;
}

static bool
in_backoff_locked(const char* ws, const char* key, int64_t now)
{
    for (size_t i = 0; i < CODING_LSP_BACKOFF_CAP; i++) {
        if (!g_backoff[i].occupied) continue;
        if (strcmp(g_backoff[i].workspace_root, ws) == 0 &&
            strcmp(g_backoff[i].server_key, key) == 0) {
            if (now < g_backoff[i].retry_after_ms) return true;
            g_backoff[i].occupied = false;
        }
    }
    return false;
}

static void
record_backoff_locked(const char* ws, const char* key, int64_t now)
{
    size_t slot = 0;
    int64_t oldest = INT64_MAX;
    for (size_t i = 0; i < CODING_LSP_BACKOFF_CAP; i++) {
        if (!g_backoff[i].occupied ||
            (strcmp(g_backoff[i].workspace_root, ws) == 0 &&
             strcmp(g_backoff[i].server_key, key) == 0)) {
            slot = i;
            break;
        }
        if (g_backoff[i].retry_after_ms < oldest) {
            oldest = g_backoff[i].retry_after_ms;
            slot = i;
        }
    }
    g_backoff[slot].occupied = true;
    snprintf(g_backoff[slot].workspace_root, sizeof(g_backoff[slot].workspace_root), "%s", ws);
    snprintf(g_backoff[slot].server_key, sizeof(g_backoff[slot].server_key), "%s", key);
    g_backoff[slot].retry_after_ms = now + CODING_LSP_BACKOFF_MS;
}

static void
clear_backoff_locked(const char* ws, const char* key)
{
    for (size_t i = 0; i < CODING_LSP_BACKOFF_CAP; i++) {
        if (g_backoff[i].occupied &&
            strcmp(g_backoff[i].workspace_root, ws) == 0 &&
            strcmp(g_backoff[i].server_key, key) == 0) {
            g_backoff[i].occupied = false;
        }
    }
}

static int
evict_idle_locked(int64_t now, int64_t ttl_ms, coding_lsp_client_t** out_dead, int* out_n)
{
    int evicted = 0;
    for (size_t i = 0; i < CODING_LSP_POOL_CAP; i++) {
        if (!g_pool[i].occupied || g_pool[i].active_users > 0) continue;
        bool dead = (!g_pool[i].client || g_pool[i].client->dead || g_pool[i].stale);
        bool expired = (ttl_ms > 0 && now - g_pool[i].last_used_ms > ttl_ms);
        if (dead || expired) {
            out_dead[(*out_n)++] = g_pool[i].client;
            memset(&g_pool[i], 0, sizeof(g_pool[i]));
            evicted++;
        }
    }
    return evicted;
}

int
coding_lsp_pool_evict_idle(void)
{
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);
    coding_lsp_client_t* to_free[CODING_LSP_POOL_CAP];
    int nf = 0;
    pthread_mutex_lock(&g_pool_mu);
    (void)evict_idle_locked(coding_lsp_now_ms(), (int64_t)cfg.idle_ttl_sec * 1000LL, to_free, &nf);
    pthread_mutex_unlock(&g_pool_mu);
    for (int i = 0; i < nf; i++) coding_lsp_client_destroy(to_free[i]);
    return nf;
}

int
coding_lsp_pool_shutdown(void)
{
    coding_lsp_client_t* to_free[CODING_LSP_POOL_CAP];
    int nf = 0;
    pthread_mutex_lock(&g_pool_mu);
    for (size_t i = 0; i < CODING_LSP_POOL_CAP; i++) {
        if (!g_pool[i].occupied) continue;
        if (g_pool[i].active_users > 0) {
            g_pool[i].stale = true;
            continue;
        }
        to_free[nf++] = g_pool[i].client;
        memset(&g_pool[i], 0, sizeof(g_pool[i]));
    }
    memset(g_backoff, 0, sizeof(g_backoff));
    pthread_mutex_unlock(&g_pool_mu);
    for (int i = 0; i < nf; i++) coding_lsp_client_destroy(to_free[i]);
    return nf;
}

coding_lsp_client_t*
coding_lsp_pool_acquire(const char* workspace_root, const coding_lsp_resolved_server_t* spec,
                        ai_sandbox_mode_t sandbox_mode, bool spawn_if_missing,
                        const volatile bool* cancel, char* err, size_t err_cap)
{
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);
    if (!cfg.enabled || !workspace_root || !spec || !spec->server_key[0]) return NULL;

    int64_t now = coding_lsp_now_ms();
    coding_lsp_client_t* to_free[CODING_LSP_POOL_CAP];
    int nf = 0;
    coding_lsp_client_t* reuse = NULL;

    pthread_mutex_lock(&g_pool_mu);
    (void)evict_idle_locked(now, (int64_t)cfg.idle_ttl_sec * 1000LL, to_free, &nf);
    for (size_t i = 0; i < CODING_LSP_POOL_CAP; i++) {
        if (!g_pool[i].occupied || g_pool[i].stale || !g_pool[i].client || g_pool[i].client->dead) continue;
        if (strcmp(g_pool[i].workspace_root, workspace_root) == 0 &&
            strcmp(g_pool[i].server_key, spec->server_key) == 0) {
            reuse = g_pool[i].client;
            g_pool[i].active_users++;
            g_pool[i].last_used_ms = now;
            break;
        }
    }
    bool blocked = (!reuse && spawn_if_missing && in_backoff_locked(workspace_root, spec->server_key, now));
    pthread_mutex_unlock(&g_pool_mu);
    for (int i = 0; i < nf; i++) coding_lsp_client_destroy(to_free[i]);

    if (reuse) return reuse;
    if (!spawn_if_missing) return NULL;
    if (blocked) {
        if (err && err_cap) snprintf(err, err_cap, "lsp server '%s' in crash backoff", spec->server_key);
        return NULL;
    }

    coding_lsp_client_t* nc = coding_lsp_client_create(
        spec, workspace_root, sandbox_mode, &cfg, cancel, err, err_cap);
    now = coding_lsp_now_ms();
    if (!nc) {
        if (!(cancel && *cancel)) {
            pthread_mutex_lock(&g_pool_mu);
            record_backoff_locked(workspace_root, spec->server_key, now);
            pthread_mutex_unlock(&g_pool_mu);
        }
        return NULL;
    }

    coding_lsp_client_t* evicted = NULL;
    pthread_mutex_lock(&g_pool_mu);
    clear_backoff_locked(workspace_root, spec->server_key);
    /* Check if another thread raced and populated the same key */
    for (size_t i = 0; i < CODING_LSP_POOL_CAP; i++) {
        if (g_pool[i].occupied && !g_pool[i].stale && g_pool[i].client && !g_pool[i].client->dead &&
            strcmp(g_pool[i].workspace_root, workspace_root) == 0 &&
            strcmp(g_pool[i].server_key, spec->server_key) == 0) {
            evicted = nc;
            nc = g_pool[i].client;
            g_pool[i].active_users++;
            g_pool[i].last_used_ms = now;
            pthread_mutex_unlock(&g_pool_mu);
            coding_lsp_client_destroy(evicted);
            return nc;
        }
    }
    int active = 0;
    size_t free_slot = CODING_LSP_POOL_CAP;
    size_t lru_slot = CODING_LSP_POOL_CAP;
    int64_t lru_ts = INT64_MAX;
    for (size_t i = 0; i < CODING_LSP_POOL_CAP; i++) {
        if (g_pool[i].occupied) {
            active++;
            if (g_pool[i].active_users == 0 && g_pool[i].last_used_ms < lru_ts) {
                lru_ts = g_pool[i].last_used_ms;
                lru_slot = i;
            }
        } else if (free_slot == CODING_LSP_POOL_CAP) {
            free_slot = i;
        }
    }
    if (active >= cfg.max_servers || free_slot == CODING_LSP_POOL_CAP) {
        if (lru_slot < CODING_LSP_POOL_CAP) {
            evicted = g_pool[lru_slot].client;
            free_slot = lru_slot;
        } else {
            pthread_mutex_unlock(&g_pool_mu);
            coding_lsp_client_destroy(nc);
            if (err && err_cap) snprintf(err, err_cap, "lsp server pool full");
            return NULL;
        }
    }
    memset(&g_pool[free_slot], 0, sizeof(g_pool[free_slot]));
    g_pool[free_slot].occupied = true;
    g_pool[free_slot].active_users = 1;
    snprintf(g_pool[free_slot].workspace_root, sizeof(g_pool[free_slot].workspace_root), "%s", workspace_root);
    snprintf(g_pool[free_slot].server_key, sizeof(g_pool[free_slot].server_key), "%s", spec->server_key);
    g_pool[free_slot].client = nc;
    g_pool[free_slot].last_used_ms = now;
    pthread_mutex_unlock(&g_pool_mu);
    if (evicted) coding_lsp_client_destroy(evicted);
    return nc;
}

void
coding_lsp_pool_release(coding_lsp_client_t* c)
{
    if (!c) return;
    bool destroy_now = false;
    pthread_mutex_lock(&g_pool_mu);
    for (size_t i = 0; i < CODING_LSP_POOL_CAP; i++) {
        if (g_pool[i].occupied && g_pool[i].client == c) {
            if (g_pool[i].active_users > 0) g_pool[i].active_users--;
            g_pool[i].last_used_ms = coding_lsp_now_ms();
            if (g_pool[i].stale && g_pool[i].active_users == 0) {
                memset(&g_pool[i], 0, sizeof(g_pool[i]));
                destroy_now = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_pool_mu);
    if (destroy_now) coding_lsp_client_destroy(c);
}

void
coding_lsp_pool_discard(coding_lsp_client_t* c)
{
    if (!c) return;
    bool destroy_now = false;
    pthread_mutex_lock(&g_pool_mu);
    for (size_t i = 0; i < CODING_LSP_POOL_CAP; i++) {
        if (g_pool[i].occupied && g_pool[i].client == c) {
            record_backoff_locked(g_pool[i].workspace_root, g_pool[i].server_key, coding_lsp_now_ms());
            g_pool[i].stale = true;
            if (g_pool[i].active_users > 0) g_pool[i].active_users--;
            if (g_pool[i].active_users == 0) {
                memset(&g_pool[i], 0, sizeof(g_pool[i]));
                destroy_now = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_pool_mu);
    if (destroy_now) coding_lsp_client_destroy(c);
}
