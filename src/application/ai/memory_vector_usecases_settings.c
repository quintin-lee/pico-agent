#include "application/ai/memory_usecases.h"
#include "application/ai/config_provider.h"
#include "common/http_safety.h"
#include "infrastructure/config/key_manager.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/vector_store.h"
#include "services/ai/model/provider.h"
#include <stdio.h>
#include <string.h>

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
        v, "collection", (base && base->collection[0]) ? base->collection : "pico_agent_memories");
    csilk_json_add_string(v, "embedding_provider", base ? base->embedding_provider : "");
    csilk_json_add_string(v, "embedding_base_url", base ? base->embedding_base_url : "");
    csilk_json_add_bool(v, "has_embedding_api_key", base && base->embedding_api_key[0] != '\0');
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
        v, "collection", (base && base->collection[0]) ? base->collection : "pico_agent_memories");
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
                snprintf(out_err, err_sz, "Invalid vector.driver; allowed values: none / qdrant");
            }
            return -1;
        }
        snprintf(cfg->vector.driver, sizeof(cfg->vector.driver), "%s", drv);
    }

    bool has_proxy = mf_http_env_has_proxy();
    char old_endpoint[512];
    char old_emb_base[512];
    snprintf(old_endpoint, sizeof(old_endpoint), "%s", cfg->vector.endpoint);
    snprintf(old_emb_base, sizeof(old_emb_base), "%s", cfg->vector.embedding_base_url);

    if (csilk_json_get(vec, "endpoint")) {
        const char* ep = csilk_json_get_string(vec, "endpoint");
        if (ep && ep[0]) {
            if (mf_http_validate_and_resolve_url(ep, 512, true, has_proxy, NULL, 0) != 0) {
                if (out_err && err_sz > 0) {
                    snprintf(out_err, err_sz, "Invalid Qdrant endpoint URL");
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
                         "Invalid vector.collection; only 1-64 alphanumeric characters plus . _ - "
                         "are allowed, and '..' is forbidden");
            }
            return -1;
        }
        snprintf(cfg->vector.collection,
                 sizeof(cfg->vector.collection),
                 "%s",
                 (col && col[0]) ? col : "pico_agent_memories");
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
                    snprintf(out_err, err_sz, "Invalid Embedding Base URL");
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
