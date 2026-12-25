#include "application/ai/memory_usecases.h"
#include "application/ai/config_provider.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_sync.h"
#include "services/ai/memory/vector_store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
set_err_out(int* out_code, char* out_msg, size_t msg_sz, int code, const char* msg)
{
    if (out_code) {
        *out_code = code;
    }
    if (out_msg && msg_sz > 0) {
        snprintf(out_msg, msg_sz, "%s", msg ? msg : "error");
    }
}

int
mf_memory_usecase_vector_status(csilk_db_pool_t* pool,
                                int64_t          user_id,
                                csilk_json_t**   out_data,
                                int*             out_code,
                                char*            out_msg,
                                size_t           msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);

    ai_config_t*            cfg = ai_config_acquire();
    ai_vector_config_t      vcfg;
    ai_embedding_endpoint_t ep;
    ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
    ai_embedding_resolve_endpoint(cfg, &vcfg, &ep);
    ai_privacy_mode_t pm =
        ai_privacy_mode_effective(ai_privacy_mode_from_env(),
                                  ai_privacy_mode_parse(cfg ? cfg->privacy_mode : NULL),
                                  AI_PRIVACY_FULL);
    if (cfg) {
        ai_config_release(cfg);
    }

    int64_t active_cnt = 0, indexed_cnt = 0, pending_cnt = 0, failed_cnt = 0;
    (void)mf_ai_memory_repo_vector_stats_ex(
        pool, user_id, &active_cnt, &indexed_cnt, &pending_cnt, &failed_cnt);

    bool   enabled = mf_vector_store_is_enabled(&vcfg);
    bool   healthy = false;
    char   health_err[256] = {0};
    size_t col_dim = 0;
    if (enabled) {
        healthy = (mf_vector_store_health_check(&vcfg, health_err, sizeof(health_err)) == 0);
        if (healthy) {
            (void)mf_vector_store_get_collection_dim(&vcfg, &col_dim, NULL, 0);
        }
    }
    bool privacy_blocked =
        enabled && ep.configured && !ai_embedding_allowed_for_privacy(pm, &ep);
    int  last_dim = mf_ai_memory_repo_last_embedded_dim(pool, user_id);
    int  expected_dim = (vcfg.embedding_dim > 0) ? vcfg.embedding_dim : last_dim;
    bool dimension_mismatch = (col_dim > 0 && expected_dim > 0 && col_dim != (size_t)expected_dim);
    int64_t stale_model_count =
        (ep.configured && ep.model[0])
            ? mf_ai_memory_repo_count_stale_model(pool, user_id, ep.model)
            : 0;

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "enabled", enabled);
    csilk_json_add_string(res, "driver", vcfg.driver);
    csilk_json_add_string(res, "collection", vcfg.collection);
    csilk_json_add_bool(res, "healthy", healthy);
    csilk_json_add_string(res, "health_error", health_err);
    csilk_json_add_bool(res, "embedding_configured", ep.configured);
    csilk_json_add_bool(res, "embedding_is_local", ep.is_local);
    csilk_json_add_string(res, "embedding_model", ep.model);
    csilk_json_add_number(res, "active_memories", (double)active_cnt);
    csilk_json_add_number(res, "indexed_memories", (double)indexed_cnt);
    csilk_json_add_number(res, "pending_outbox", (double)pending_cnt);
    csilk_json_add_number(res, "failed_outbox", (double)failed_cnt);
    csilk_json_add_bool(res, "privacy_blocked", privacy_blocked);
    csilk_json_add_bool(res, "dimension_mismatch", dimension_mismatch);
    csilk_json_add_number(res, "collection_dim", (double)col_dim);
    csilk_json_add_number(res, "expected_dim", (double)expected_dim);
    csilk_json_add_number(res, "stale_model_count", (double)stale_model_count);

    explicit_bzero(&vcfg, sizeof(vcfg));
    ai_embedding_endpoint_clear(&ep);
    *out_data = res;
    set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_vector_reindex(csilk_db_pool_t* pool,
                                 int64_t          user_id,
                                 csilk_json_t**   out_data,
                                 int*             out_code,
                                 char*            out_msg,
                                 size_t           msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);
    int queued = mf_ai_memory_outbox_enqueue_reindex_user(pool, user_id);
    if (queued < 0) {
        set_err_out(out_code, out_msg, msg_sz, 500, "Failed to enqueue index rebuild");
        return -1;
    }
    ai_memory_sync_kick(pool);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "queued", (double)queued);
    *out_data = res;
    set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_vector_test(const csilk_json_t* body,
                              csilk_json_t**      out_data,
                              int*                out_code,
                              char*               out_msg,
                              size_t              msg_sz)
{
    if (!out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }

    ai_config_t* cfg = ai_config_acquire();
    ai_config_t  tmp_cfg;
    memset(&tmp_cfg, 0, sizeof(tmp_cfg));
    if (cfg) {
        tmp_cfg.vector = cfg->vector;
        tmp_cfg.providers = cfg->providers;
        tmp_cfg.provider_count = cfg->provider_count;
        snprintf(tmp_cfg.default_provider,
                 sizeof(tmp_cfg.default_provider),
                 "%s",
                 cfg->default_provider);
    }

    if (body && csilk_json_get(body, "vector")) {
        char verr[256] = {0};
        if (mf_memory_usecase_vector_settings_apply(&tmp_cfg, body, verr, sizeof(verr)) != 0) {
            if (cfg) {
                ai_config_release(cfg);
            }
            explicit_bzero(&tmp_cfg.vector, sizeof(tmp_cfg.vector));
            set_err_out(out_code, out_msg, msg_sz, 1002, verr);
            return -1;
        }
    }

    ai_vector_config_t      vcfg;
    ai_embedding_endpoint_t ep;
    ai_vector_config_resolve_effective(&tmp_cfg.vector, &vcfg);
    ai_embedding_resolve_endpoint(&tmp_cfg, &vcfg, &ep);
    if (cfg) {
        ai_config_release(cfg);
    }

    char qerr[256] = {0};
    bool qdrant_ok = mf_vector_store_is_enabled(&vcfg) &&
                     (mf_vector_store_health_check(&vcfg, qerr, sizeof(qerr)) == 0);

    char   eerr[256] = {0};
    float* vec = NULL;
    size_t dim = 0;
    bool   emb_ok = false;
    if (ep.configured) {
        if (ai_embedding_generate_ex(
                &ep, "pico-agent vector probe", "query", 15000, &vec, &dim, eerr, sizeof(eerr)) ==
                0 &&
            vec && dim > 0) {
            emb_ok = true;
            if (qdrant_ok) {
                (void)mf_vector_store_ensure_collection(&vcfg, dim, qerr, sizeof(qerr));
            }
        }
        free(vec);
    } else {
        snprintf(eerr, sizeof(eerr), "embedding endpoint not configured");
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "qdrant_ok", qdrant_ok);
    csilk_json_add_string(res, "qdrant_error", qerr);
    csilk_json_add_bool(res, "embedding_ok", emb_ok);
    csilk_json_add_string(res, "embedding_error", eerr);
    csilk_json_add_number(res, "embedding_dim", (double)dim);
    csilk_json_add_bool(res, "embedding_is_local", ep.is_local);

    explicit_bzero(&tmp_cfg.vector, sizeof(tmp_cfg.vector));
    explicit_bzero(&vcfg, sizeof(vcfg));
    ai_embedding_endpoint_clear(&ep);

    *out_data = res;
    set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_vector_retry_failed(csilk_db_pool_t* pool,
                                      int64_t          user_id,
                                      csilk_json_t**   out_data,
                                      int*             out_code,
                                      char*            out_msg,
                                      size_t           msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);
    int retried = mf_ai_memory_outbox_retry_failed(pool, user_id);
    if (retried < 0) {
        set_err_out(out_code, out_msg, msg_sz, 500, "Error retrying failed queue");
        return -1;
    }
    if (retried > 0) {
        ai_memory_sync_kick(pool);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "retried", (double)retried);
    *out_data = res;
    set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}

int
mf_memory_usecase_vector_reset_collection(csilk_db_pool_t* pool,
                                          csilk_json_t**   out_data,
                                          int*             out_code,
                                          char*            out_msg,
                                          size_t           msg_sz)
{
    if (!pool || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "Invalid parameter");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);

    ai_config_t*       cfg = ai_config_acquire();
    ai_vector_config_t vcfg;
    ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
    if (cfg) {
        ai_config_release(cfg);
    }

    if (!mf_vector_store_is_enabled(&vcfg)) {
        explicit_bzero(&vcfg, sizeof(vcfg));
        set_err_out(out_code, out_msg, msg_sz, 1004, "Vector index is not enabled");
        return -1;
    }
    char derr[256] = {0};
    int  drc = mf_vector_store_delete_collection(&vcfg, derr, sizeof(derr));
    explicit_bzero(&vcfg, sizeof(vcfg));
    if (drc != 0) {
        set_err_out(
            out_code, out_msg, msg_sz, 500, derr[0] ? derr : "Failed to delete vector collection");
        return -1;
    }
    int queued = mf_ai_memory_repo_clear_embedded_all(pool);
    if (queued < 0) {
        set_err_out(out_code, out_msg, msg_sz, 500, "Failed to reset index state");
        return -1;
    }
    ai_memory_sync_kick(pool);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "reset", true);
    csilk_json_add_number(res, "queued", (double)queued);
    *out_data = res;
    set_err_out(out_code, out_msg, msg_sz, 0, "ok");
    return 0;
}
