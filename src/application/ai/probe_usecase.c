#include "application/ai/probe_usecase.h"
#include "application/ai/config_provider.h"
#include "services/ai/model/provider.h"
#include "common/http_safety.h"
#include "infrastructure/config/key_manager.h"
#include "csilk/drivers/ai.h"
#include <curl/curl.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
format_friendly_error(const char* raw_err, char* out_buf, size_t out_cap)
{
    if (!raw_err || !raw_err[0]) {
        snprintf(out_buf, out_cap, "AI request failed");
        return;
    }
    if (strstr(raw_err, "401") || strstr(raw_err, "Unauthorized")) {
        snprintf(out_buf, out_cap, "API key is invalid or expired; check the key configuration for the corresponding provider in settings");
    } else if (strstr(raw_err, "403") || strstr(raw_err, "Forbidden")) {
        snprintf(out_buf, out_cap, "Insufficient permissions; verify that this API key is allowed to call the current model");
    } else if (strstr(raw_err, "404") || strstr(raw_err, "Not Found")) {
        snprintf(out_buf, out_cap, "Model or endpoint does not exist; check the model name and Base URL configuration");
    } else if (strstr(raw_err, "429") || strstr(raw_err, "Too Many Requests") ||
               strstr(raw_err, "rate limit") || strstr(raw_err, "quota")) {
        snprintf(out_buf, out_cap, "Rate limit exceeded or insufficient account quota; retry later or check your account balance");
    } else if (strstr(raw_err, "500") || strstr(raw_err, "Internal Server Error")) {
        snprintf(out_buf, out_cap, "AI provider server error, please retry later");
    } else if (strstr(raw_err, "502") || strstr(raw_err, "503") || strstr(raw_err, "504") ||
               strstr(raw_err, "Bad Gateway") || strstr(raw_err, "Service Unavailable")) {
        snprintf(out_buf, out_cap, "AI service temporarily unavailable or gateway timeout; check network connectivity or retry later");
    } else if (strstr(raw_err, "timeout") || strstr(raw_err, "timed out") ||
               strstr(raw_err, "Timeout")) {
        snprintf(out_buf, out_cap, "Request timed out; check network connectivity or switch to a faster inference service");
    } else if (strstr(raw_err, "connection refused") || strstr(raw_err, "connect failed") ||
               strstr(raw_err, "Couldn't connect")) {
        snprintf(
            out_buf, out_cap, "Cannot connect to AI service; check that the Base URL is correct and the service is running");
    } else {
        snprintf(out_buf, out_cap, "%s", raw_err);
    }
}

int
ai_usecase_test_connection(const csilk_json_t*  body,
                           csilk_json_t**       out_resp,
                           ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!body || !out_resp) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid request parameters");
        return -1;
    }

    ai_config_t* cfg = ai_config_acquire();

    const char* id =
        csilk_json_get_string(body, "id") ? csilk_json_get_string(body, "id") : "openai";
    const char* base_url = csilk_json_get_string(body, "base_url");
    const char* k_enc = csilk_json_get_string(body, "api_key_enc");
    const char* k = csilk_json_get_string(body, "api_key");
    const char* model = csilk_json_get_string(body, "model");

    char key_buf[512] = {0};
    if (k_enc && k_enc[0]) {
        size_t dec_len = sizeof(key_buf);
        if (auth_key_decrypt(k_enc, key_buf, &dec_len) != 0) {
            explicit_bzero(key_buf, sizeof(key_buf));
            ai_config_release(cfg);
            out_res->code = 1002;
            snprintf(out_res->message, sizeof(out_res->message), "Failed to decrypt api_key_enc");
            return -1;
        }
    } else if (k && k[0]) {
        snprintf(key_buf, sizeof(key_buf), "%s", k);
    } else {
        /* Safe API key reuse: only reuse the key when the request shares the same origin as the saved provider,
         * to avoid leaking the saved secret to an external base_url supplied by the caller */
        ai_provider_t* old_p = ai_config_find_provider(cfg, id);
        if (old_p && old_p->api_key[0] && mf_http_same_origin(base_url, old_p->base_url)) {
            if (ai_provider_resolve_api_key(old_p, key_buf, sizeof(key_buf)) != 0) {
                snprintf(key_buf, sizeof(key_buf), "%s", old_p->api_key);
            }
        } else {
            snprintf(key_buf, sizeof(key_buf), "dummy");
        }
    }

    const char* req_drv = csilk_json_get_string(body, "driver");
    const ai_provider_t* old_drv_p = ai_config_find_provider(cfg, id);
    /* An explicit driver value of "auto" is a reset contract: discard the stored driver and infer it only from provider id / base_url */
    const bool req_drv_reset = (req_drv && req_drv[0] && strcmp(req_drv, "auto") == 0);
    const char* eff_drv =
        (req_drv && req_drv[0] && !req_drv_reset)
            ? req_drv
            : (req_drv_reset ? NULL : (old_drv_p ? old_drv_p->driver : NULL));
    const char* dname = ai_model_resolve_driver_ex(eff_drv, id, base_url);
    /* If the request does not provide base_url, reuse the saved provider base_url; apply the same validation as for a request base_url */
    const char* eff_base_url = (base_url && base_url[0]) ? base_url : NULL;
    if (!eff_base_url && old_drv_p && old_drv_p->base_url[0]) {
        eff_base_url = old_drv_p->base_url;
    }
    if (eff_base_url && eff_base_url[0]) {
        bool allow_local = ai_provider_allow_local(dname);
        if (mf_http_validate_and_resolve_url(
                eff_base_url, 512, allow_local, mf_http_env_has_proxy(), NULL, 0) != 0) {
            explicit_bzero(key_buf, sizeof(key_buf));
            ai_config_release(cfg);
            out_res->code = 1002;
            snprintf(out_res->message, sizeof(out_res->message), "Invalid or restricted AI Base URL");
            return -1;
        }
    }
    csilk_ai_t* test_ai = csilk_ai_new(dname, key_buf, eff_base_url);
    explicit_bzero(key_buf, sizeof(key_buf));
    if (!test_ai) {
        csilk_json_t* resp = csilk_json_object();
        csilk_json_add_bool(resp, "success", false);
        csilk_json_add_number(resp, "latency_ms", 0);
        csilk_json_add_string(resp, "message", "Failed to create AI driver");
        ai_config_release(cfg);
        *out_resp = resp;
        out_res->code = 0;
        snprintf(out_res->message, sizeof(out_res->message), "ok");
        return 0;
    }

    struct timespec t1, t2;
    clock_gettime(CLOCK_MONOTONIC, &t1);

    const char* test_model = model;
    if (!test_model || !test_model[0]) {
        ai_provider_t* p = ai_config_find_provider(cfg, id);
        if (p && p->model_count > 0 && p->models[0] && p->models[0][0]) {
            test_model = p->models[0];
        } else if (strcmp(id, "deepseek") == 0) {
            test_model = "deepseek-chat";
        } else if (strcmp(id, "openai") == 0) {
            test_model = "gpt-4o-mini";
        } else if (strcmp(id, "qwen") == 0) {
            test_model = "qwen-plus";
        } else if (strcmp(id, "ollama") == 0) {
            test_model = "llama3";
        } else {
            test_model = "default";
        }
    }

    csilk_ai_message_t      msg = {.role = "user", .content = "ping"};
    csilk_ai_chat_request_t req = {
        .model = test_model,
        .messages = &msg,
        .message_count = 1,
        .stream = 0,
        .timeout_ms = 10000,
    };
    csilk_ai_chat_response_t res = {0};
    int                      rc = csilk_ai_chat(test_ai, &req, &res);
    clock_gettime(CLOCK_MONOTONIC, &t2);

    long latency_ms = (t2.tv_sec - t1.tv_sec) * 1000 + (t2.tv_nsec - t1.tv_nsec) / 1000000;
    if (latency_ms < 0) {
        latency_ms = 0;
    }

    csilk_json_t* resp = csilk_json_object();
    if (rc == 0) {
        csilk_json_add_bool(resp, "success", true);
        csilk_json_add_number(resp, "latency_ms", (double)latency_ms);
        csilk_json_add_string(resp, "message", "Connection succeeded");
    } else {
        const char* raw_err =
            (res.error_message && res.error_message[0]) ? res.error_message : "Connection timed out or failed";
        char friendly_err[512];
        format_friendly_error(raw_err, friendly_err, sizeof(friendly_err));
        csilk_json_add_bool(resp, "success", false);
        csilk_json_add_number(resp, "latency_ms", (double)latency_ms);
        csilk_json_add_string(resp, "message", friendly_err);
    }

    csilk_ai_chat_response_free(&res);
    csilk_ai_free(test_ai);
    ai_config_release(cfg);

    *out_resp = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
ai_usecase_fetch_models(const csilk_json_t*  body,
                        csilk_json_t**       out_resp,
                        ai_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!body || !out_resp) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid request parameters");
        return -1;
    }

    ai_config_t* cfg = ai_config_acquire();

    const char* id =
        csilk_json_get_string(body, "id") ? csilk_json_get_string(body, "id") : "openai";
    const char* base_url = csilk_json_get_string(body, "base_url");
    const char* k_enc = csilk_json_get_string(body, "api_key_enc");
    const char* k = csilk_json_get_string(body, "api_key");

    const char* req_drv = csilk_json_get_string(body, "driver");
    const ai_provider_t* old_drv_p = ai_config_find_provider(cfg, id);
    const char* eff_base_url =
        (base_url && base_url[0]) ? base_url : ((old_drv_p && old_drv_p->base_url[0]) ? old_drv_p->base_url : NULL);

    char        key_buf[512] = {0};
    const char* raw_k = (k_enc && k_enc[0]) ? k_enc : k;
    if (raw_k && raw_k[0]) {
        size_t dec_len = sizeof(key_buf);
        if (auth_key_decrypt(raw_k, key_buf, &dec_len) != 0) {
            size_t _k_len = strlen(raw_k);
            size_t _copy_len = _k_len < sizeof(key_buf) - 1 ? _k_len : sizeof(key_buf) - 1;
            memcpy(key_buf, raw_k, _copy_len);
            key_buf[_copy_len] = '\0';
        }
    } else {
        /* Safe API key reuse: only reuse the key when the request shares the same origin as the saved provider,
         * to avoid leaking the key for another domain to an attacker-controlled base_url */
        if (old_drv_p && old_drv_p->api_key[0] &&
            mf_http_same_origin(eff_base_url, old_drv_p->base_url)) {
            if (ai_provider_resolve_api_key(old_drv_p, key_buf, sizeof(key_buf)) != 0) {
                size_t _src_len = strlen(old_drv_p->api_key);
                size_t _copy_len = _src_len < sizeof(key_buf) - 1 ? _src_len : sizeof(key_buf) - 1;
                memcpy(key_buf, old_drv_p->api_key, _copy_len);
                key_buf[_copy_len] = '\0';
            }
        } else {
            snprintf(key_buf, sizeof(key_buf), "dummy");
        }
    }

    if (strpbrk(key_buf, "\r\n") != NULL) {
        explicit_bzero(key_buf, sizeof(key_buf));
        ai_config_release(cfg);
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid API key header characters");
        return -1;
    }

    /* An explicit driver value of "auto" is a reset contract: discard the stored driver and infer it only from provider id / base_url */
    const bool req_drv_reset = (req_drv && req_drv[0] && strcmp(req_drv, "auto") == 0);
    const char* eff_drv =
        (req_drv && req_drv[0] && !req_drv_reset)
            ? req_drv
            : (req_drv_reset ? NULL : (old_drv_p ? old_drv_p->driver : NULL));
    const char* dname = ai_model_resolve_driver_ex(eff_drv, id, eff_base_url);
    bool        is_anthropic = (strcmp(dname, "anthropic") == 0);

    char url[512];
    if (eff_base_url && eff_base_url[0]) {
        size_t blen = strlen(eff_base_url);
        if (eff_base_url[blen - 1] == '/') {
            snprintf(url, sizeof(url), "%smodels", eff_base_url);
        } else {
            snprintf(url, sizeof(url), "%s/models", eff_base_url);
        }
    } else {
        snprintf(url,
                 sizeof(url),
                 "%s",
                 is_anthropic ? "https://api.anthropic.com/v1/models"
                              : "https://api.openai.com/v1/models");
    }

    char resolve_entry[320] = {0};
    bool allow_local = ai_provider_allow_local(dname);
    if (mf_http_validate_and_resolve_url(
            url, sizeof(url), allow_local, mf_http_env_has_proxy(), resolve_entry, sizeof(resolve_entry)) != 0) {
        explicit_bzero(key_buf, sizeof(key_buf));
        ai_config_release(cfg);
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid or restricted AI Base URL");
        return -1;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        explicit_bzero(key_buf, sizeof(key_buf));
        ai_config_release(cfg);
        out_res->code = 500;
        snprintf(out_res->message, sizeof(out_res->message), "Failed to initialize CURL");
        return -1;
    }

    mf_curl_buf_t chunk = {.data = malloc(1), .size = 0, .cap = 1, .max_bytes = MF_CURL_MAX_4MB};
    if (chunk.data) {
        chunk.data[0] = '\0';
    }

    struct curl_slist* headers = NULL;
    char               auth_hdr[600];
    if (is_anthropic) {
        snprintf(auth_hdr, sizeof(auth_hdr), "x-api-key: %s", key_buf);
        explicit_bzero(key_buf, sizeof(key_buf));
        headers = curl_slist_append(headers, auth_hdr);
        explicit_bzero(auth_hdr, sizeof(auth_hdr));
        headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    } else {
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", key_buf);
        explicit_bzero(key_buf, sizeof(key_buf));
        headers = curl_slist_append(headers, auth_hdr);
        explicit_bzero(auth_hdr, sizeof(auth_hdr));
    }

    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mf_curl_bounded_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void*)&chunk);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

    CURLcode res = curl_easy_perform(curl);
    long     http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    csilk_json_t* out = csilk_json_object();
    csilk_json_t* model_arr = csilk_json_array();

    if (res == CURLE_OK && http_code == 200 && chunk.data) {
        csilk_json_t* parsed = csilk_json_parse(chunk.data);
        if (parsed) {
            const csilk_json_t* data_arr = csilk_json_get(parsed, "data");
            if (data_arr && csilk_json_is_array(data_arr)) {
                size_t dsz = csilk_json_array_size(data_arr);
                for (size_t i = 0; i < dsz; i++) {
                    const csilk_json_t* item = csilk_json_array_get(data_arr, i);
                    const char*         mid = csilk_json_get_string(item, "id");
                    if (mid && mid[0]) {
                        csilk_json_array_append(model_arr, csilk_json_string_new(mid));
                    }
                }
            }
            const csilk_json_t* models_arr = csilk_json_get(parsed, "models");
            if (models_arr && csilk_json_is_array(models_arr)) {
                size_t msz = csilk_json_array_size(models_arr);
                for (size_t i = 0; i < msz; i++) {
                    const csilk_json_t* item = csilk_json_array_get(models_arr, i);
                    const char*         mid = csilk_json_get_string(item, "name");
                    if (!mid) {
                        mid = csilk_json_get_string(item, "id");
                    }
                    if (!mid) {
                        mid = csilk_json_string_value(item);
                    }
                    if (mid && mid[0]) {
                        csilk_json_array_append(model_arr, csilk_json_string_new(mid));
                    }
                }
            }
            csilk_json_free(parsed);
        }
    }

    free(chunk.data);
    ai_config_release(cfg);
    csilk_json_add_array(out, "models", model_arr);

    *out_resp = out;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}
