#include "application/ai/memory_usecases.h"
#include "application/ai/config_provider.h"
#include "common/db.h"
#include "common/http_safety.h"
#include "infrastructure/config/key_manager.h"
#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/memory_sync.h"
#include "services/ai/memory/vector_store.h"
#include "services/ai/model/provider.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
mf_memory_usecase_vector_status(csilk_db_pool_t*          pool,
                                int64_t        user_id,
                                csilk_json_t** out_data,
                                int*           out_code,
                                char*          out_msg,
                                size_t         msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "参数错误");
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
mf_memory_usecase_vector_reindex(csilk_db_pool_t*          pool,
                                 int64_t        user_id,
                                 csilk_json_t** out_data,
                                 int*           out_code,
                                 char*          out_msg,
                                 size_t         msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "参数错误");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);
    int queued = mf_ai_memory_outbox_enqueue_reindex_user(pool, user_id);
    if (queued < 0) {
        set_err_out(out_code, out_msg, msg_sz, 500, "入队重建索引失败");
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
        set_err_out(out_code, out_msg, msg_sz, 1002, "参数错误");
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
                &ep, "minefolio vector probe", "query", 15000, &vec, &dim, eerr, sizeof(eerr)) ==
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
mf_memory_usecase_vector_retry_failed(csilk_db_pool_t*          pool,
                                      int64_t        user_id,
                                      csilk_json_t** out_data,
                                      int*           out_code,
                                      char*          out_msg,
                                      size_t         msg_sz)
{
    if (!pool || user_id <= 0 || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "参数错误");
        return -1;
    }
    ai_memory_sync_flush_completions(pool);
    int retried = mf_ai_memory_outbox_retry_failed(pool, user_id);
    if (retried < 0) {
        set_err_out(out_code, out_msg, msg_sz, 500, "重试失败队列出错");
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
mf_memory_usecase_vector_reset_collection(csilk_db_pool_t*          pool,
                                          csilk_json_t** out_data,
                                          int*           out_code,
                                          char*          out_msg,
                                          size_t         msg_sz)
{
    if (!pool || !out_data) {
        set_err_out(out_code, out_msg, msg_sz, 1002, "参数错误");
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
        set_err_out(out_code, out_msg, msg_sz, 1004, "向量索引未启用");
        return -1;
    }
    char derr[256] = {0};
    int  drc = mf_vector_store_delete_collection(&vcfg, derr, sizeof(derr));
    explicit_bzero(&vcfg, sizeof(vcfg));
    if (drc != 0) {
        set_err_out(out_code, out_msg, msg_sz, 500, derr[0] ? derr : "删除向量集合失败");
        return -1;
    }
    int queued = mf_ai_memory_repo_clear_embedded_all(pool);
    if (queued < 0) {
        set_err_out(out_code, out_msg, msg_sz, 500, "重置索引状态失败");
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

csilk_json_t*
mf_memory_usecase_vector_settings_json(const ai_config_t* cfg)
{
    const ai_vector_config_t* base = cfg ? &cfg->vector : NULL;
    ai_vector_config_t        eff;
    ai_vector_config_resolve_effective(base, &eff);

    csilk_json_t* v = csilk_json_object();
    csilk_json_add_string(v, "driver", (base && base->driver[0]) ? base->driver : "none");
    csilk_json_add_string(v, "endpoint", base ? base->endpoint : "");
    csilk_json_add_bool(v, "has_api_key", base && base->api_key[0] != '\0');
    csilk_json_add_string(
        v, "collection", (base && base->collection[0]) ? base->collection : "minefolio_memories");
    csilk_json_add_string(v, "embedding_provider", base ? base->embedding_provider : "");
    csilk_json_add_string(v, "embedding_base_url", base ? base->embedding_base_url : "");
    csilk_json_add_bool(
        v, "has_embedding_api_key", base && base->embedding_api_key[0] != '\0');
    csilk_json_add_string(v, "embedding_model", base ? base->embedding_model : "");
    csilk_json_add_number(v, "embedding_dim", base ? (double)base->embedding_dim : 0.0);

    csilk_json_add_string(v, "effective_driver", eff.driver);
    csilk_json_add_string(v, "effective_endpoint", eff.endpoint);
    csilk_json_add_string(v, "effective_collection", eff.collection);
    csilk_json_add_string(v, "effective_embedding_model", eff.embedding_model);
    explicit_bzero(&eff, sizeof(eff));
    return v;
}

csilk_json_t*
mf_memory_usecase_vector_serialize_raw(const ai_config_t* cfg)
{
    const ai_vector_config_t* base = cfg ? &cfg->vector : NULL;
    csilk_json_t*             v = csilk_json_object();
    csilk_json_add_string(v, "driver", (base && base->driver[0]) ? base->driver : "none");
    csilk_json_add_string(v, "endpoint", base ? base->endpoint : "");
    csilk_json_add_string(v, "api_key", base ? base->api_key : "");
    csilk_json_add_string(
        v, "collection", (base && base->collection[0]) ? base->collection : "minefolio_memories");
    csilk_json_add_string(v, "embedding_provider", base ? base->embedding_provider : "");
    csilk_json_add_string(v, "embedding_base_url", base ? base->embedding_base_url : "");
    csilk_json_add_string(v, "embedding_api_key", base ? base->embedding_api_key : "");
    csilk_json_add_string(v, "embedding_model", base ? base->embedding_model : "");
    csilk_json_add_int(v, "embedding_dim", base ? base->embedding_dim : 0);
    return v;
}

static void
apply_secret_field(const csilk_json_t* obj,
                   const char*         key,
                   const char*         enc_key,
                   char*               dst,
                   size_t              dst_sz)
{
    const char* raw_enc = enc_key ? csilk_json_get_string(obj, enc_key) : NULL;
    const char* raw = (raw_enc && raw_enc[0]) ? raw_enc : csilk_json_get_string(obj, key);
    if (!raw || !raw[0]) {
        return;
    }
    if (strcmp(raw, "__CLEAR__") == 0) {
        explicit_bzero(dst, dst_sz);
        return;
    }
    char   dec[512] = {0};
    size_t dlen = sizeof(dec);
    if (auth_key_decrypt(raw, dec, &dlen) == 0) {
        snprintf(dst, dst_sz, "%s", dec);
    } else {
        snprintf(dst, dst_sz, "%s", raw);
    }
    explicit_bzero(dec, sizeof(dec));
}

static bool
is_valid_qdrant_collection(const char* col)
{
    if (!col || !col[0]) {
        return false;
    }
    size_t len = strlen(col);
    if (len > 64 || strstr(col, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)col[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
              ch == '.' || ch == '_' || ch == '-')) {
            return false;
        }
    }
    return true;
}

static bool
env_has_http_proxy(void)
{
    const char* keys[] = {"HTTPS_PROXY", "HTTP_PROXY", "https_proxy", "http_proxy", NULL};
    for (int i = 0; keys[i]; i++) {
        const char* v = getenv(keys[i]);
        if (v && v[0]) {
            return true;
        }
    }
    return false;
}

static bool
json_has_nonempty_secret(const csilk_json_t* obj, const char* key, const char* enc_key)
{
    const char* v1 = enc_key ? csilk_json_get_string(obj, enc_key) : NULL;
    const char* v2 = key ? csilk_json_get_string(obj, key) : NULL;
    return (v1 && v1[0] != '\0') || (v2 && v2[0] != '\0');
}

int
mf_memory_usecase_vector_settings_apply(ai_config_t*        cfg,
                                        const csilk_json_t* body,
                                        char*               out_err,
                                        size_t              err_sz)
{
    if (!cfg || !body) {
        return 0;
    }
    const csilk_json_t* vec = csilk_json_get(body, "vector");
    if (!vec || !csilk_json_is_object(vec)) {
        return 0;
    }

    const char* drv = csilk_json_get_string(vec, "driver");
    if (drv) {
        if (strcmp(drv, "none") != 0 && strcmp(drv, "qdrant") != 0) {
            if (out_err && err_sz > 0) {
                snprintf(out_err, err_sz, "无效的 vector.driver，允许值为 none / qdrant");
            }
            return -1;
        }
        snprintf(cfg->vector.driver, sizeof(cfg->vector.driver), "%s", drv);
    }

    bool has_proxy = env_has_http_proxy();
    char old_endpoint[512];
    char old_emb_base[512];
    snprintf(old_endpoint, sizeof(old_endpoint), "%s", cfg->vector.endpoint);
    snprintf(old_emb_base, sizeof(old_emb_base), "%s", cfg->vector.embedding_base_url);

    if (csilk_json_get(vec, "endpoint")) {
        const char* ep = csilk_json_get_string(vec, "endpoint");
        if (ep && ep[0]) {
            if (mf_http_validate_and_resolve_url(ep, 512, true, has_proxy, NULL, 0) != 0) {
                if (out_err && err_sz > 0) {
                    snprintf(out_err, err_sz, "非法的 Qdrant endpoint URL");
                }
                return -1;
            }
            if (old_endpoint[0] && !mf_http_same_origin(ep, old_endpoint) &&
                !json_has_nonempty_secret(vec, "api_key", "api_key_enc")) {
                explicit_bzero(cfg->vector.api_key, sizeof(cfg->vector.api_key));
            }
        }
        snprintf(cfg->vector.endpoint, sizeof(cfg->vector.endpoint), "%s", ep ? ep : "");
    }

    apply_secret_field(
        vec, "api_key", "api_key_enc", cfg->vector.api_key, sizeof(cfg->vector.api_key));

    if (csilk_json_get(vec, "collection")) {
        const char* col = csilk_json_get_string(vec, "collection");
        if (col && col[0] && !is_valid_qdrant_collection(col)) {
            if (out_err && err_sz > 0) {
                snprintf(out_err,
                         err_sz,
                         "非法的 vector.collection，仅允许 1~64 位字母数字及 . _ - 且禁止 ..");
            }
            return -1;
        }
        snprintf(cfg->vector.collection,
                 sizeof(cfg->vector.collection),
                 "%s",
                 (col && col[0]) ? col : "minefolio_memories");
    }
    if (csilk_json_get(vec, "embedding_provider")) {
        const char* epv = csilk_json_get_string(vec, "embedding_provider");
        snprintf(cfg->vector.embedding_provider,
                 sizeof(cfg->vector.embedding_provider),
                 "%s",
                 epv ? epv : "");
    }
    if (csilk_json_get(vec, "embedding_base_url")) {
        const char* ebu = csilk_json_get_string(vec, "embedding_base_url");
        if (ebu && ebu[0]) {
            const ai_provider_t* emb_prov =
                cfg->vector.embedding_provider[0]
                    ? ai_config_find_provider(cfg, cfg->vector.embedding_provider)
                    : NULL;
            const char* emb_drv =
                emb_prov ? ai_provider_resolve_driver(emb_prov)
                         : ai_model_resolve_driver(cfg->vector.embedding_provider, ebu);
            bool local_ok =
                ai_embedding_is_local_endpoint_ex(ebu, cfg->vector.embedding_provider, emb_drv) ||
                ai_provider_allow_local(emb_drv);
            if (mf_http_validate_and_resolve_url(ebu, 512, local_ok, has_proxy, NULL, 0) != 0) {
                if (out_err && err_sz > 0) {
                    snprintf(out_err, err_sz, "非法的 Embedding Base URL");
                }
                return -1;
            }
            if (old_emb_base[0] && !mf_http_same_origin(ebu, old_emb_base) &&
                !json_has_nonempty_secret(vec, "embedding_api_key", "embedding_api_key_enc")) {
                explicit_bzero(
                    cfg->vector.embedding_api_key, sizeof(cfg->vector.embedding_api_key));
            }
        }
        snprintf(cfg->vector.embedding_base_url,
                 sizeof(cfg->vector.embedding_base_url),
                 "%s",
                 ebu ? ebu : "");
    }

    apply_secret_field(vec,
                       "embedding_api_key",
                       "embedding_api_key_enc",
                       cfg->vector.embedding_api_key,
                       sizeof(cfg->vector.embedding_api_key));

    if (csilk_json_get(vec, "embedding_model")) {
        const char* em = csilk_json_get_string(vec, "embedding_model");
        snprintf(cfg->vector.embedding_model,
                 sizeof(cfg->vector.embedding_model),
                 "%s",
                 em ? em : "");
    }
    const csilk_json_t* edim = csilk_json_get(vec, "embedding_dim");
    if (edim && csilk_json_is_number(edim)) {
        int d = (int)csilk_json_number_value(edim);
        cfg->vector.embedding_dim = d > 0 ? d : 0;
    }
    return 0;
}

static bool
vec_is_expired_date(const char* expires_at)
{
    if (!expires_at || !expires_at[0]) {
        return false;
    }
    time_t    now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char today[16];
    strftime(today, sizeof(today), "%Y-%m-%d", &tm_now);
    return strncmp(expires_at, today, 10) < 0;
}

void
mf_memory_vector_try_dedup(csilk_db_pool_t*                       pool,
                           const mf_memory_save_cmd_t* cmd,
                           const char*                 clean_title,
                           const char*                 clean_content,
                           char*                       norm_key,
                           size_t                      norm_key_sz,
                           csilk_json_t**              io_existing,
                           bool*                       out_dedup_merged,
                           csilk_json_t**              out_similar_arr)
{
    *out_dedup_merged = false;
    *out_similar_arr = NULL;
    if (*io_existing) {
        return;
    }

    ai_config_t*            cfg = ai_config_acquire();
    ai_vector_config_t      vcfg;
    ai_embedding_endpoint_t ep;
    ai_vector_config_resolve_effective(cfg ? &cfg->vector : NULL, &vcfg);
    ai_embedding_resolve_endpoint(cfg, &vcfg, &ep);
    if (cfg) {
        ai_config_release(cfg);
    }

    if (!mf_vector_store_is_enabled(&vcfg) ||
        !ai_embedding_allowed_for_privacy((ai_privacy_mode_t)cmd->privacy_mode, &ep)) {
        explicit_bzero(&vcfg, sizeof(vcfg));
        ai_embedding_endpoint_clear(&ep);
        return;
    }

    char qtext[1200];
    if (clean_title[0]) {
        snprintf(qtext, sizeof(qtext), "[%s] %s: %s", cmd->kind, clean_title, clean_content);
    } else {
        snprintf(qtext, sizeof(qtext), "[%s] %s", cmd->kind, clean_content);
    }

    float* vec = NULL;
    size_t dim = 0;
    char   err[128] = {0};
    int64_t eff_lid = (cmd->ledger_id > 0) ? cmd->ledger_id : 0;
    if (ai_embedding_generate_ex(
            &ep, qtext, "query", ep.is_local ? 2000 : 5000, &vec, &dim, err, sizeof(err)) == 0 &&
        vec && dim > 0) {
        mf_vector_hit_t hits[5];
        size_t          hcnt = 0;
        if (mf_vector_store_search_filtered(&vcfg,
                                            vec,
                                            dim,
                                            cmd->user_id,
                                            eff_lid,
                                            3,
                                            0.85f,
                                            hits,
                                            5,
                                            &hcnt,
                                            err,
                                            sizeof(err)) == 0 &&
            hcnt > 0) {
            for (size_t i = 0; i < hcnt; i++) {
                if (hits[i].id <= 0) {
                    continue;
                }
                csilk_json_t* cand = mf_ai_memory_repo_get(pool, cmd->user_id, hits[i].id);
                if (!cand) {
                    continue;
                }
                const char* cst = csilk_json_get_string(cand, "status");
                const char* cexp = csilk_json_get_string(cand, "expires_at");
                if ((cst && cst[0] && strcmp(cst, "active") != 0) || vec_is_expired_date(cexp)) {
                    csilk_json_free(cand);
                    continue;
                }
                if (hits[i].score >= 0.92f && !*io_existing &&
                    db_get_int(cand, "ledger_id") == eff_lid &&
                    db_get_int(cand, "locked") == 0 && db_get_int(cand, "enabled") == 1 &&
                    strcmp(csilk_json_get_string(cand, "kind") ? csilk_json_get_string(cand, "kind")
                                                               : "",
                           cmd->kind) == 0) {
                    const char* ck = csilk_json_get_string(cand, "memory_key");
                    if (ck && ck[0]) {
                        snprintf(norm_key, norm_key_sz, "%s", ck);
                        *io_existing = cand;
                        *out_dedup_merged = true;
                        break;
                    }
                }
                if (!*out_similar_arr) {
                    *out_similar_arr = csilk_json_array();
                }
                csilk_json_t* sim = csilk_json_object();
                csilk_json_add_int(sim, "id", hits[i].id);
                csilk_json_add_string(
                    sim, "memory_key", csilk_json_get_string(cand, "memory_key"));
                csilk_json_add_string(sim, "title", csilk_json_get_string(cand, "title"));
                csilk_json_add_number(sim, "score", (double)hits[i].score);
                csilk_json_array_append(*out_similar_arr, sim);
                csilk_json_free(cand);
            }
        }
    }
    free(vec);
    explicit_bzero(&vcfg, sizeof(vcfg));
    ai_embedding_endpoint_clear(&ep);
}

void
mf_memory_lexical_try_dedup(csilk_db_pool_t*                       pool,
                            const mf_memory_save_cmd_t* cmd,
                            const char*                 clean_title,
                            const char*                 clean_content,
                            char*                       norm_key,
                            size_t                      norm_key_sz,
                            csilk_json_t**              io_existing,
                            bool*                       out_dedup_merged,
                            csilk_json_t**              out_similar_arr)
{
    if (!pool || !cmd || !io_existing || *io_existing || !clean_content || !clean_content[0]) {
        return;
    }
    int64_t       eff_lid = (cmd->ledger_id > 0) ? cmd->ledger_id : 0;
    csilk_json_t* list = mf_ai_memory_repo_list_ex(
        pool, cmd->user_id, eff_lid, false, false, cmd->kind, "active", NULL);
    if (!list || !csilk_json_is_array(list)) {
        if (list) {
            csilk_json_free(list);
        }
        return;
    }

    char cand_text[1200];
    snprintf(cand_text, sizeof(cand_text), "%s %s", clean_title ? clean_title : "", clean_content);

    size_t n = csilk_json_array_size(list);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* cand = csilk_json_array_get(list, i);
        if (!cand || db_get_int(cand, "ledger_id") != eff_lid) {
            continue;
        }
        const char* ct = csilk_json_get_string(cand, "title");
        const char* cc = csilk_json_get_string(cand, "content");
        const char* ck = csilk_json_get_string(cand, "memory_key");
        if (!ck || !ck[0] || !cc || !cc[0]) {
            continue;
        }
        char row_text[1200];
        snprintf(row_text, sizeof(row_text), "%s %s", ct ? ct : "", cc);
        double sim = ai_memory_lexical_overlap(cand_text, row_text);
        if (sim >= 0.85 && db_get_int(cand, "locked") == 0 && db_get_int(cand, "enabled") == 1 &&
            !*io_existing) {
            snprintf(norm_key, norm_key_sz, "%s", ck);
            *io_existing = csilk_json_copy(cand);
            if (out_dedup_merged) {
                *out_dedup_merged = true;
            }
            break;
        }
        if (sim >= 0.60 && out_similar_arr) {
            if (!*out_similar_arr) {
                *out_similar_arr = csilk_json_array();
            }
            if (csilk_json_array_size(*out_similar_arr) < 3) {
                csilk_json_t* s = csilk_json_object();
                csilk_json_add_int(s, "id", db_get_int(cand, "id"));
                csilk_json_add_string(s, "memory_key", ck);
                csilk_json_add_string(s, "title", ct ? ct : "");
                csilk_json_add_number(s, "score", sim);
                csilk_json_array_append(*out_similar_arr, s);
            }
        }
    }
    csilk_json_free(list);
}
