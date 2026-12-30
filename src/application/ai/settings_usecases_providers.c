/**
 * @file settings_usecases_providers.c
 * @brief Providers-array ingestion for the settings update use case, extracted
 *        from settings_usecases.c (file-size split): per-provider api_key
 *        decryption/inheritance, driver normalization and base-url validation.
 *        Caller holds the settings write lock and owns cfg lifetime.
 */
#include "application/ai/usecases.h"
#include "application/ai/memory_usecases.h"
#include "application/ai/settings_usecases_priv.h"
#include "application/ai/config_provider.h"
#include "domain/ai/rules.h"
#include "services/ai/model/provider.h"
#include "common/ai_config.h"
#include "common/http_safety.h"
#include "infrastructure/config/key_manager.h"
#include "csilk/csilk.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int
ai_settings_apply_providers_block(ai_config_t* cfg, const csilk_json_t* body, ai_usecase_result_t* out_res)
{
const csilk_json_t* prov_arr = csilk_json_get(body, "providers");
if (prov_arr && csilk_json_is_array(prov_arr)) {
    int            pc = (int)csilk_json_array_size(prov_arr);
    ai_provider_t* new_provs = NULL;
    if (pc > 0) {
        new_provs = (ai_provider_t*)calloc((size_t)pc, sizeof(ai_provider_t));
        if (!new_provs) {
            ai_config_free(cfg);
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
            const char* in_burl = csilk_json_get_string(p, "base_url");
            const char* k_enc = csilk_json_get_string(p, "api_key_enc");
            const char* k = csilk_json_get_string(p, "api_key");
            if (k_enc && k_enc[0]) {
                char   dec_buf[512] = {0};
                size_t dec_len = sizeof(dec_buf);
                if (auth_key_decrypt(k_enc, dec_buf, &dec_len) != 0) {
                    explicit_bzero(dec_buf, sizeof(dec_buf));
                    for (int k_i = 0; k_i <= i; k_i++) {
                        explicit_bzero(new_provs[k_i].api_key, sizeof(new_provs[k_i].api_key));
                        free(new_provs[k_i].models);
                    }
                    free(new_provs);
                    ai_config_free(cfg);
                    out_res->code = 1002;
                    snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt api_key_enc");
                    return -1;
                }
                snprintf(new_provs[i].api_key, sizeof(new_provs[i].api_key), "%.*s", (int)dec_len, dec_buf);
                explicit_bzero(dec_buf, sizeof(dec_buf));
            } else if (k && k[0]) {
                snprintf(new_provs[i].api_key, sizeof(new_provs[i].api_key), "%s", k);
            } else {
                ai_provider_t* old_p = ai_config_find_provider(cfg, pid);
                if (old_p && old_p->api_key[0] && mf_http_same_origin(in_burl, old_p->base_url)) {
                    snprintf(new_provs[i].api_key, sizeof(new_provs[i].api_key), "%s", old_p->api_key);
                } else if (!old_p || old_p->api_key[0] == '\0') {
                    ai_config_t* snap = ai_config_acquire();
                    if (snap) {
                        old_p = ai_config_find_provider(snap, pid);
                        if (old_p && old_p->api_key[0] && mf_http_same_origin(in_burl, old_p->base_url)) {
                            snprintf(new_provs[i].api_key, sizeof(new_provs[i].api_key), "%s", old_p->api_key);
                        }
                        ai_config_release(snap);
                    }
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
                        ai_config_free(cfg);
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
                ai_provider_t* old_drv_p = ai_config_find_provider(cfg, pid);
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
                    ai_config_free(cfg);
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
                ai_provider_t*      old_pi_p = ai_config_find_provider(cfg, pid);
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
    if (cfg->providers) {
            for (int i = 0; i < cfg->provider_count; i++) {
                explicit_bzero(cfg->providers[i].api_key, sizeof(cfg->providers[i].api_key));
                if (cfg->providers[i].models) {
                    for (int j = 0; cfg->providers[i].models[j]; j++) {
                        free(cfg->providers[i].models[j]);
                    }
                    free(cfg->providers[i].models);
                }
            }
            free(cfg->providers);
        }
        cfg->providers = new_provs;
        cfg->provider_count = pc;
    }
    return 0;
}
