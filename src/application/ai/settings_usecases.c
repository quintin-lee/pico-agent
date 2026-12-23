#include "application/ai/usecases.h"
#include "application/ai/memory_usecases.h"
#include "application/ai/config_provider.h"
#include "domain/ai/rules.h"
#include "infrastructure/repositories/ai_settings_repo_impl.h"
#include "services/ai/tools/mask.h"
#include "services/ai/model/provider.h"
#include "common/ai_config.h"
#include "common/http_safety.h"
#include "common/db.h"
#include "infrastructure/config/key_manager.h"
#include "infrastructure/config/secret.h"
#include "csilk/csilk.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t s_settings_write_lock = PTHREAD_MUTEX_INITIALIZER;

static void
parse_string_array(const csilk_json_t* arr, char*** out_ptrs, int* out_count)
{
    if (!arr || !csilk_json_is_array(arr)) {
        *out_ptrs = NULL;
        *out_count = 0;
        return;
    }
    int n = csilk_json_array_size(arr);
    *out_ptrs = (char**)malloc(sizeof(char*) * (size_t)(n + 1));
    if (!*out_ptrs) {
        *out_count = 0;
        return;
    }
    *out_count = n;
    for (size_t i = 0; i < (size_t)n; i++) {
        const char* s = csilk_json_string_value(csilk_json_array_get(arr, i));
        (*out_ptrs)[i] = s ? strdup(s) : strdup("");
    }
    (*out_ptrs)[n] = NULL;
}

int
ai_usecase_models_list(csilk_json_t** out_data, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    ai_config_t* cfg = ai_config_acquire();
    if (!cfg) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "AI config not loaded");
        return -1;
    }

    csilk_json_t* out = csilk_json_array();
    for (int i = 0; i < cfg->provider_count; i++) {
        csilk_json_t* p = csilk_json_object();
        csilk_json_add_string(p, "provider_id", cfg->providers[i].id);
        csilk_json_add_string(p, "provider_name", cfg->providers[i].name);
        csilk_json_t* ml = csilk_json_array();
        for (int j = 0; j < cfg->providers[i].model_count; j++) {
            csilk_json_add_item(ml, csilk_json_string_new(cfg->providers[i].models[j]));
        }
        csilk_json_add_array(p, "models", ml);
        csilk_json_array_append(out, p);
    }

    ai_config_release(cfg);
    *out_data = out;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_settings_get(csilk_json_t** out_data, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!out_data) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    ai_config_t* cfg = ai_config_acquire();
    if (!cfg) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "AI config not loaded");
        return -1;
    }

    csilk_json_t* out = csilk_json_object();
    csilk_json_t* prov_arr = csilk_json_array();
    for (int i = 0; i < cfg->provider_count; i++) {
        csilk_json_t* p = csilk_json_object();
        csilk_json_add_string(p, "id", cfg->providers[i].id);
        csilk_json_add_string(p, "name", cfg->providers[i].name);
        if (cfg->providers[i].driver[0] != '\0') {
            csilk_json_add_string(p, "driver", cfg->providers[i].driver);
        }
        csilk_json_add_string(p, "base_url", cfg->providers[i].base_url);
        csilk_json_add_bool(p, "has_api_key", cfg->providers[i].api_key[0] != '\0');
        csilk_json_t* ml = csilk_json_array();
        for (int j = 0; j < cfg->providers[i].model_count; j++) {
            csilk_json_add_item(ml, csilk_json_string_new(cfg->providers[i].models[j]));
        }
        csilk_json_add_array(p, "models", ml);
        if (cfg->providers[i].price_input > 0.0 || cfg->providers[i].price_output > 0.0) {
            csilk_json_add_number(p, "price_input", cfg->providers[i].price_input);
            csilk_json_add_number(p, "price_output", cfg->providers[i].price_output);
        }
        csilk_json_array_append(prov_arr, p);
    }
    csilk_json_add_array(out, "providers", prov_arr);
    csilk_json_add_string(out, "default_provider", cfg->default_provider);
    csilk_json_add_string(out, "default_model", cfg->default_model);
    csilk_json_add_number(out, "context_size", (double)cfg->context_size);
    csilk_json_add_string(out, "system_prompt", cfg->system_prompt);
    const char* cfg_pm =
        ai_privacy_mode_to_string(ai_privacy_mode_parse(cfg->privacy_mode));
    const char* eff_pm = ai_privacy_mode_to_string(ai_privacy_mode_effective(
        ai_privacy_mode_from_env(), ai_privacy_mode_parse(cfg->privacy_mode), AI_PRIVACY_FULL));
    csilk_json_add_string(out, "privacy_mode", cfg_pm);
    csilk_json_add_string(out, "effective_privacy_mode", eff_pm);
    csilk_json_add_object(out, "vector", mf_memory_usecase_vector_settings_json(cfg));

    *out_data = out;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    ai_config_release(cfg);
    return 0;
}

static int
ai_usecase_settings_update_locked(csilk_db_pool_t* pool, const csilk_json_t* body, ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!body) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Request body must be JSON");
        return -1;
    }

    csilk_db_pool_t* db_pool = pool;
    ai_config_t      cfg = {0};
    char*            db_json = db_pool ? mf_ai_settings_repo_load(db_pool) : NULL;
    if (db_json) {
        ai_config_load_json(db_json, &cfg);
        explicit_bzero(db_json, strlen(db_json));
        free(db_json);
    } else {
        const char* cfg_path = config_env_get("AI_CONFIG", NULL, 0, "config/ai.json");
        ai_config_load(cfg_path, &cfg);
    }

    const csilk_json_t* prov_arr = csilk_json_get(body, "providers");
    if (prov_arr && csilk_json_is_array(prov_arr)) {
        int            pc = (int)csilk_json_array_size(prov_arr);
        ai_provider_t* new_provs = NULL;
        if (pc > 0) {
            new_provs = (ai_provider_t*)calloc((size_t)pc, sizeof(ai_provider_t));
            if (!new_provs) {
                ai_config_free(&cfg);
                out_res->code = 500;
                snprintf(out_res->message, sizeof(out_res->message), "Out of memory");
                return -1;
            }
            for (int i = 0; i < pc; i++) {
                const csilk_json_t* p = csilk_json_array_get(prov_arr, i);
                const char*         pid =
                    csilk_json_get_string(p, "id") ? csilk_json_get_string(p, "id") : "";
                strncpy(new_provs[i].id, pid, sizeof(new_provs[i].id) - 1);
                strncpy(new_provs[i].name,
                        csilk_json_get_string(p, "name") ? csilk_json_get_string(p, "name") : "",
                        sizeof(new_provs[i].name) - 1);
                const char* k_enc = csilk_json_get_string(p, "api_key_enc");
                const char* k = csilk_json_get_string(p, "api_key");
                const char* raw_k = (k_enc && k_enc[0]) ? k_enc : k;
                if (raw_k && raw_k[0]) {
                    char   dec_buf[512] = {0};
                    size_t dec_len = sizeof(dec_buf);
                    if (auth_key_decrypt(raw_k, dec_buf, &dec_len) == 0) {
                        size_t _copy_len = dec_len < sizeof(new_provs[i].api_key) - 1
                                               ? dec_len
                                               : sizeof(new_provs[i].api_key) - 1;
                        memcpy(new_provs[i].api_key, dec_buf, _copy_len);
                        new_provs[i].api_key[_copy_len] = '\0';
                    } else {
                        size_t _rk_len = strlen(raw_k);
                        size_t _copy_len = _rk_len < sizeof(new_provs[i].api_key) - 1
                                               ? _rk_len
                                               : sizeof(new_provs[i].api_key) - 1;
                        memcpy(new_provs[i].api_key, raw_k, _copy_len);
                        new_provs[i].api_key[_copy_len] = '\0';
                    }
                    explicit_bzero(dec_buf, sizeof(dec_buf));
                } else {
                    ai_provider_t* old_p = ai_config_find_provider(&cfg, pid);
                    if (!old_p || old_p->api_key[0] == '\0') {
                        ai_config_t* snap = ai_config_acquire();
                        if (snap) {
                            old_p = ai_config_find_provider(snap, pid);
                            if (old_p && old_p->api_key[0]) {
                                size_t _src_len = strlen(old_p->api_key);
                                size_t _copy_len = _src_len < sizeof(new_provs[i].api_key) - 1
                                                       ? _src_len
                                                       : sizeof(new_provs[i].api_key) - 1;
                                memcpy(new_provs[i].api_key, old_p->api_key, _copy_len);
                                new_provs[i].api_key[_copy_len] = '\0';
                            }
                            ai_config_release(snap);
                        }
                    } else if (old_p && old_p->api_key[0]) {
                        size_t _src_len = strlen(old_p->api_key);
                        size_t _copy_len = _src_len < sizeof(new_provs[i].api_key) - 1
                                               ? _src_len
                                               : sizeof(new_provs[i].api_key) - 1;
                        memcpy(new_provs[i].api_key, old_p->api_key, _copy_len);
                        new_provs[i].api_key[_copy_len] = '\0';
                    }
                }
                /* Distinguish a 'missing field' (no driver key in JSON) from an 'explicit value' (including empty string / "auto" / known driver)
                 * - Missing: inherit the previous driver (avoid accidental overwrite when the frontend form omits it)
                 * - Explicit "" or "auto": clear, re-infer at runtime from provider id / base_url
                 * - Explicit known driver (openai/anthropic/ollama): store the normalized value
                 * - Explicit unknown driver: reject with an error */
                const csilk_json_t* drv_field = csilk_json_get(p, "driver");
                const char* in_drv = csilk_json_get_string(p, "driver");
                if (drv_field && csilk_json_is_string(drv_field)) {
                    /* Explicitly include the driver field (including empty string) */
                    if (in_drv && in_drv[0]) {
                        const char* norm_drv = ai_provider_normalize_driver(in_drv);
                        if (!norm_drv) {
                            for (int k_i = 0; k_i <= i; k_i++) {
                                explicit_bzero(new_provs[k_i].api_key, sizeof(new_provs[k_i].api_key));
                                if (new_provs[k_i].models) {
                                    for (int m_j = 0; new_provs[k_i].models[m_j]; m_j++) {
                                        free(new_provs[k_i].models[m_j]);
                                    }
                                    free(new_provs[k_i].models);
                                }
                            }
                            free(new_provs);
                            ai_config_free(&cfg);
                            out_res->code = 1002;
                            snprintf(out_res->message,
                                     sizeof(out_res->message),
                                     "Unsupported AI driver type");
                            return -1;
                        }
                        if (strcmp(norm_drv, "auto") == 0) {
                            /* Explicit "auto": clear the old driver value */
                            new_provs[i].driver[0] = '\0';
                        } else {
                            snprintf(new_provs[i].driver,
                                     sizeof(new_provs[i].driver),
                                     "%s",
                                     norm_drv);
                        }
                    } else {
                        /* Explicit empty string: clear the old driver value */
                        new_provs[i].driver[0] = '\0';
                    }
                } else {
                    /* Field missing: inherit the old driver */
                    ai_provider_t* old_drv_p = ai_config_find_provider(&cfg, pid);
                    if (old_drv_p && old_drv_p->driver[0]) {
                        snprintf(new_provs[i].driver,
                                 sizeof(new_provs[i].driver),
                                 "%s",
                                 old_drv_p->driver);
                    } else {
                        ai_config_t* snap = ai_config_acquire();
                        if (snap) {
                            ai_provider_t* snap_p = ai_config_find_provider(snap, pid);
                            if (snap_p && snap_p->driver[0]) {
                                snprintf(new_provs[i].driver,
                                         sizeof(new_provs[i].driver),
                                         "%s",
                                         snap_p->driver);
                            }
                            ai_config_release(snap);
                        }
                    }
                }
                const char* in_burl = csilk_json_get_string(p, "base_url");
                if (in_burl && in_burl[0]) {
                    const char* dname =
                        ai_model_resolve_driver_ex(new_provs[i].driver, pid, in_burl);
                    bool        allow_local = ai_provider_allow_local(dname);
                    if (mf_http_validate_and_resolve_url(in_burl, 512, allow_local, true, NULL, 0) !=
                        0) {
                        for (int k_i = 0; k_i <= i; k_i++) {
                            explicit_bzero(new_provs[k_i].api_key, sizeof(new_provs[k_i].api_key));
                            if (new_provs[k_i].models) {
                                for (int m_j = 0; new_provs[k_i].models[m_j]; m_j++) {
                                    free(new_provs[k_i].models[m_j]);
                                }
                                free(new_provs[k_i].models);
                            }
                        }
                        free(new_provs);
                        ai_config_free(&cfg);
                        out_res->code = 1002;
                        snprintf(out_res->message,
                                 sizeof(out_res->message),
                                 "Invalid or restricted AI Base URL");
                        return -1;
                    }
                }
                strncpy(new_provs[i].base_url,
                        in_burl ? in_burl : "",
                        sizeof(new_provs[i].base_url) - 1);
                parse_string_array(
                    csilk_json_get(p, "models"), &new_provs[i].models, &new_provs[i].model_count);
                /* Pass through price fields: use body value when present, otherwise inherit old config (avoid zeroing out) */
                {
                    const csilk_json_t* body_pi = csilk_json_get(p, "price_input");
                    const csilk_json_t* body_po = csilk_json_get(p, "price_output");
                    ai_provider_t*      old_pi_p = ai_config_find_provider(&cfg, pid);
                    if (!old_pi_p) {
                        ai_config_t* snap = ai_config_acquire();
                        bool         found_in_snap = false;
                        if (snap) {
                            ai_provider_t* snap_p = ai_config_find_provider(snap, pid);
                            if (snap_p) {
                                new_provs[i].price_input = snap_p->price_input;
                                new_provs[i].price_output = snap_p->price_output;
                                found_in_snap = true;
                            }
                            ai_config_release(snap);
                        }
                        if (found_in_snap) {
                            new_provs[i].price_input = (body_pi && csilk_json_is_number(body_pi))
                                                           ? csilk_json_number_value(body_pi)
                                                           : new_provs[i].price_input;
                            new_provs[i].price_output = (body_po && csilk_json_is_number(body_po))
                                                            ? csilk_json_number_value(body_po)
                                                            : new_provs[i].price_output;
                        } else {
                            new_provs[i].price_input = (body_pi && csilk_json_is_number(body_pi))
                                                           ? csilk_json_number_value(body_pi)
                                                           : 0.0;
                            new_provs[i].price_output = (body_po && csilk_json_is_number(body_po))
                                                            ? csilk_json_number_value(body_po)
                                                            : 0.0;
                        }
                    } else {
                        new_provs[i].price_input = (body_pi && csilk_json_is_number(body_pi))
                                                       ? csilk_json_number_value(body_pi)
                                                       : old_pi_p->price_input;
                        new_provs[i].price_output = (body_po && csilk_json_is_number(body_po))
                                                        ? csilk_json_number_value(body_po)
                                                        : old_pi_p->price_output;
                    }
                }
            }
        }
        if (cfg.providers) {
                for (int i = 0; i < cfg.provider_count; i++) {
                    explicit_bzero(cfg.providers[i].api_key, sizeof(cfg.providers[i].api_key));
                    if (cfg.providers[i].models) {
                        for (int j = 0; cfg.providers[i].models[j]; j++) {
                            free(cfg.providers[i].models[j]);
                        }
                        free(cfg.providers[i].models);
                    }
                }
                free(cfg.providers);
            }
            cfg.providers = new_provs;
            cfg.provider_count = pc;
    }

    const char* dp = csilk_json_get_string(body, "default_provider");
    if (dp) {
        strncpy(cfg.default_provider, dp, sizeof(cfg.default_provider) - 1);
    }
    const char* dm = csilk_json_get_string(body, "default_model");
    if (dm) {
        strncpy(cfg.default_model, dm, sizeof(cfg.default_model) - 1);
    }
    const csilk_json_t* csv = csilk_json_get(body, "context_size");
    if (csv) {
        double v = csilk_json_number_value(csv);
        cfg.context_size = mf_ai_rule_clamp_context_size((int)v);
    }
    const char* sp = csilk_json_get_string(body, "system_prompt");
    if (sp) {
        strncpy(cfg.system_prompt, sp, sizeof(cfg.system_prompt) - 1);
    }
    const char* pm = csilk_json_get_string(body, "privacy_mode");
    if (pm && pm[0]) {
        if (strcmp(pm, "full") != 0 && strcmp(pm, "quantized") != 0 &&
            strcmp(pm, "ratio_only") != 0) {
            ai_config_free(&cfg);
            out_res->code = 1002;
            snprintf(out_res->message,
                     sizeof(out_res->message),
                     "Invalid privacy_mode; allowed values: full / quantized / ratio_only");
            return -1;
        }
        snprintf(cfg.privacy_mode, sizeof(cfg.privacy_mode), "%s", pm);
    } else if (!cfg.privacy_mode[0]) {
        snprintf(cfg.privacy_mode, sizeof(cfg.privacy_mode), "%s", "full");
    }

    char vec_err[256] = {0};
    if (mf_memory_usecase_vector_settings_apply(&cfg, body, vec_err, sizeof(vec_err)) != 0) {
        ai_config_free(&cfg);
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "%s", vec_err[0] ? vec_err : "Invalid vector configuration");
        return -1;
    }

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* prov_arr_out = csilk_json_array();
    for (int i = 0; i < cfg.provider_count; i++) {
        csilk_json_t* p = csilk_json_object();
        csilk_json_add_string(p, "id", cfg.providers[i].id);
        csilk_json_add_string(p, "name", cfg.providers[i].name);
        if (cfg.providers[i].driver[0] != '\0') {
            csilk_json_add_string(p, "driver", cfg.providers[i].driver);
        }
        csilk_json_add_string(p, "api_key", cfg.providers[i].api_key);
        csilk_json_add_string(p, "base_url", cfg.providers[i].base_url);
        csilk_json_t* ml = csilk_json_array();
        for (int j = 0; j < cfg.providers[i].model_count; j++) {
            csilk_json_array_append(ml, csilk_json_string_new(cfg.providers[i].models[j]));
        }
        csilk_json_add_array(p, "models", ml);
        if (cfg.providers[i].price_input > 0.0 || cfg.providers[i].price_output > 0.0) {
            csilk_json_add_number(p, "price_input", cfg.providers[i].price_input);
            csilk_json_add_number(p, "price_output", cfg.providers[i].price_output);
        }
        csilk_json_array_append(prov_arr_out, p);
    }
    csilk_json_add_array(root, "providers", prov_arr_out);
    csilk_json_add_string(root, "default_provider", cfg.default_provider);
    csilk_json_add_string(root, "default_model", cfg.default_model);
    csilk_json_add_number(root, "context_size", (double)cfg.context_size);
    csilk_json_add_string(root, "system_prompt", cfg.system_prompt);
    csilk_json_add_string(root, "privacy_mode", cfg.privacy_mode);
    csilk_json_add_object(root, "vector", mf_memory_usecase_vector_serialize_raw(&cfg));
    size_t slen = 0;
    char*  json = csilk_json_serialize(root, &slen);
    csilk_json_free(root);

    int db_save_ok = -1;
    if (json) {
        if (db_pool) {
            db_save_ok = mf_ai_settings_repo_save(db_pool, json);
        }
        explicit_bzero(json, slen);
        free(json);
    }

    const char* cfg_path = config_env_get("AI_CONFIG", NULL, 0, "config/ai.json");
    int         file_save_ok = ai_config_save(cfg_path, &cfg);

    ai_config_free(&cfg);

    if (db_save_ok != 0 && file_save_ok != 0) {
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to save configuration");
        return -1;
    }

    ai_config_provider_reload(db_pool);

    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_settings_update(csilk_db_pool_t* pool, const csilk_json_t* body, ai_usecase_result_t* out_res)
{
    pthread_mutex_lock(&s_settings_write_lock);
    int rc = ai_usecase_settings_update_locked(pool, body, out_res);
    pthread_mutex_unlock(&s_settings_write_lock);
    return rc;
}
