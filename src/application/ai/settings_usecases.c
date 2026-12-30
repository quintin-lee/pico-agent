#include "application/ai/usecases.h"
#include "application/ai/memory_usecases.h"
#include "application/ai/settings_usecases_priv.h"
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

void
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

    if (ai_settings_apply_providers_block(&cfg, body, out_res) != 0) {
        return -1;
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
