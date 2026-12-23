#include "application/ai/config_provider.h"
#include "infrastructure/repositories/ai_settings_repo_impl.h"
#include "services/ai/model/provider.h"
#include "infrastructure/config/secret.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <stdatomic.h>
#include <pthread.h>

/**
 * Immutable AI config snapshot + reference counting (RCU style):
 * Writers (init/reload) build a new snapshot and atomically swap g_snapshot;
 * readers hold references via ai_config_acquire()/ai_config_release(),
 * ensuring config and prebuilt csilk_ai_t instances are not freed prematurely during streaming sessions and use cases.
 */
typedef struct ai_config_snapshot_s {
    ai_config_t config;      /* Deep copy, owned exclusively by the snapshot */
    csilk_ai_t* ai_instance; /* Prebuilt instance (may be NULL) */
    atomic_int  refcount;    /* Writer initially holds 1; incremented on reader acquire */
} ai_config_snapshot_t;

static ai_config_snapshot_t* volatile g_snapshot = NULL;
static pthread_mutex_t g_snapshot_lock = PTHREAD_MUTEX_INITIALIZER;

static ai_config_snapshot_t*
make_snapshot(ai_config_t* config_src, csilk_ai_t* instance)
{
    ai_config_snapshot_t* s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->config = *config_src;      /* Shallow copy of struct scalars; internal heap memory owned exclusively by the snapshot */
    s->ai_instance = instance;
    atomic_init(&s->refcount, 1); /* Writer holds one reference */
    return s;
}

static void
snapshot_writer_release(ai_config_snapshot_t* s)
{
    if (!s) {
        return;
    }
    int old = atomic_fetch_sub(&s->refcount, 1);
    if (old == 1) {
        ai_config_free(&s->config);
        if (s->ai_instance) {
            csilk_ai_free(s->ai_instance);
        }
        free(s);
    }
}

ai_config_t*
ai_config_acquire(void)
{
    pthread_mutex_lock(&g_snapshot_lock);
    ai_config_snapshot_t* s = g_snapshot;
    if (s) {
        atomic_fetch_add(&s->refcount, 1);
    }
    pthread_mutex_unlock(&g_snapshot_lock);
    return s ? &s->config : NULL;
}

void
ai_config_release(ai_config_t* cfg)
{
    if (!cfg) {
        return;
    }
    ai_config_snapshot_t* s =
        (ai_config_snapshot_t*)((char*)cfg - offsetof(ai_config_snapshot_t, config));
    int old = atomic_fetch_sub(&s->refcount, 1);
    if (old == 1) {
        ai_config_free(&s->config);
        if (s->ai_instance) {
            csilk_ai_free(s->ai_instance);
        }
        free(s);
    }
}

csilk_ai_t*
ai_config_get_ai_instance(const ai_config_t* cfg)
{
    if (!cfg) {
        return NULL;
    }
    const ai_config_snapshot_t* s =
        (const ai_config_snapshot_t*)((const char*)cfg - offsetof(ai_config_snapshot_t, config));
    return s->ai_instance;
}

int
ai_config_provider_reload(csilk_db_pool_t* pool)
{
    csilk_db_pool_t* db_pool = pool;
    ai_config_t      cfg_copy = {0};
    char*            json = db_pool ? mf_ai_settings_repo_load(db_pool) : NULL;
    int              loaded_from_db = 0;

    if (json) {
        loaded_from_db = (ai_config_load_json(json, &cfg_copy) == 0);
        explicit_bzero(json, strlen(json));
        free(json);
    }
    if (!loaded_from_db) {
        const char* cfg_path = config_env_get("AI_CONFIG", NULL, 0, "config/ai.json");
        if (ai_config_load(cfg_path, &cfg_copy) != 0) {
            fprintf(stderr,
                    "WARN: could not load ai_config from %s; keeping prior snapshot\n",
                    cfg_path);
            return -1;
        }
    }

    ai_provider_t* prov = ai_config_default_provider(&cfg_copy);
    csilk_ai_t*    new_inst = NULL;
    if (prov) {
        char        api_key_buf[512];
        const char* key =
            (ai_provider_resolve_api_key(prov, api_key_buf, sizeof(api_key_buf)) == 0)
                ? api_key_buf
                : "";
        const char* dname = ai_provider_resolve_driver(prov);
        new_inst = csilk_ai_new(dname, key, prov->base_url[0] ? prov->base_url : NULL);
        explicit_bzero(api_key_buf, sizeof(api_key_buf));
        if (!new_inst) {
            fprintf(stderr, "WARN: failed to create AI instance for provider '%s'\n", prov->id);
        }
    } else {
        fprintf(stderr,
                "WARN: default provider '%s' not found; AI remains unconfigured\n",
                cfg_copy.default_provider);
    }

    pthread_mutex_lock(&g_snapshot_lock);
    ai_config_snapshot_t* old_snap = g_snapshot;
    ai_config_snapshot_t* new_snap = make_snapshot(&cfg_copy, new_inst);
    if (new_snap) {
        g_snapshot = new_snap;
        if (old_snap) {
            snapshot_writer_release(old_snap);
        }
    } else {
        ai_config_free(&cfg_copy);
        if (new_inst) {
            csilk_ai_free(new_inst);
        }
    }
    pthread_mutex_unlock(&g_snapshot_lock);

    return new_snap ? 0 : -1;
}

int
ai_config_provider_apply_env_overrides(const char* base_url, const char* model)
{
    if ((!base_url || !base_url[0]) && (!model || !model[0])) {
        return 0;
    }
    const char* cfg_path = config_env_get("AI_CONFIG", NULL, 0, "config/ai.json");
    ai_config_t cfg_copy = {0};
    if (ai_config_load(cfg_path, &cfg_copy) != 0) {
        return -1;
    }
    ai_provider_t* prov = ai_config_default_provider(&cfg_copy);
    if (!prov || (prov->api_key[0] != '\0' &&
                  strcmp(prov->api_key, "REPLACE_WITH_YOUR_API_KEY") != 0)) {
        ai_config_free(&cfg_copy);
        return 0;
    }
    if (base_url && base_url[0]) {
        snprintf(prov->base_url, sizeof(prov->base_url), "%s", base_url);
    }
    if (model && model[0]) {
        snprintf(cfg_copy.default_model, sizeof(cfg_copy.default_model), "%s", model);
    }

    char        api_key_buf[512];
    const char* key =
        (ai_provider_resolve_api_key(prov, api_key_buf, sizeof(api_key_buf)) == 0)
            ? api_key_buf
            : "";
    const char* dname = ai_provider_resolve_driver(prov);
    csilk_ai_t* new_inst = csilk_ai_new(dname, key, prov->base_url[0] ? prov->base_url : NULL);
    explicit_bzero(api_key_buf, sizeof(api_key_buf));

    pthread_mutex_lock(&g_snapshot_lock);
    ai_config_snapshot_t* old_snap = g_snapshot;
    ai_config_snapshot_t* new_snap = make_snapshot(&cfg_copy, new_inst);
    if (new_snap) {
        g_snapshot = new_snap;
        if (old_snap) {
            snapshot_writer_release(old_snap);
        }
    } else {
        ai_config_free(&cfg_copy);
        if (new_inst) {
            csilk_ai_free(new_inst);
        }
    }
    pthread_mutex_unlock(&g_snapshot_lock);
    return new_snap ? 0 : -1;
}

void
ai_config_provider_init(csilk_db_pool_t* pool)
{
    ai_config_provider_reload(pool);
}

void
ai_config_provider_shutdown(void)
{
    pthread_mutex_lock(&g_snapshot_lock);
    ai_config_snapshot_t* old_snap = g_snapshot;
    g_snapshot = NULL;
    pthread_mutex_unlock(&g_snapshot_lock);

    if (old_snap) {
        snapshot_writer_release(old_snap);
    }
}
