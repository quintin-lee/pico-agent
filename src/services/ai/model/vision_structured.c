#include "services/ai/model/vision_structured.h"
#include "services/ai/model/vision.h"
#include "services/ai/model/provider.h"
#include "services/ai/tools/mask.h"
#include "application/ai/config_provider.h"
#include "common/ai_config.h"
#include "common/http_safety.h"
#include "csilk/csilk.h"
#include <curl/curl.h>
#include <ctype.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static _Atomic(ai_vision_structured_hook_fn) g_structured_hook = NULL;

void
ai_vision_structured_set_test_hook(ai_vision_structured_hook_fn fn)
{
    atomic_store(&g_structured_hook, fn);
}

static void
set_err(char* err_buf, size_t err_cap, const char* msg)
{
    if (err_buf && err_cap > 0 && msg) {
        snprintf(err_buf, err_cap, "%s", msg);
    }
}

static char*
strip_b64_newlines(const char* b64, size_t len)
{
    char* clean = malloc(len + 1);
    if (!clean) {
        return NULL;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (b64[i] != '\r' && b64[i] != '\n') {
            clean[j++] = b64[i];
        }
    }
    clean[j] = '\0';
    return clean;
}

static void
build_structured_endpoint_url(const ai_provider_t* prov,
                                const char*          driver,
                                char*                out_url,
                                size_t               out_cap)
{
    bool        is_anthropic = (driver && strcmp(driver, "anthropic") == 0);
    bool        is_ollama = (driver && strcmp(driver, "ollama") == 0);
    const char* default_base =
        is_anthropic ? "https://api.anthropic.com/v1"
                     : (is_ollama ? "http://localhost:11434/v1" : "https://api.openai.com/v1");
    const char* base = (prov && prov->base_url[0] != '\0') ? prov->base_url : default_base;
    size_t      blen = strlen(base);
    while (blen > 0 && (base[blen - 1] == '/' || isspace((unsigned char)base[blen - 1]))) {
        blen--;
    }

    if (is_anthropic) {
        if (strstr(base, "/messages")) {
            snprintf(out_url, out_cap, "%.*s", (int)blen, base);
        } else if (blen >= 3 && strncmp(base + blen - 3, "/v1", 3) == 0) {
            snprintf(out_url, out_cap, "%.*s/messages", (int)blen, base);
        } else {
            snprintf(out_url, out_cap, "%.*s/v1/messages", (int)blen, base);
        }
    } else if (strstr(base, "/chat/completions")) {
        snprintf(out_url, out_cap, "%.*s", (int)blen, base);
    } else if (strncmp(base, "https://api.openai.com", 22) == 0 && !strstr(base, "/v1")) {
        snprintf(out_url, out_cap, "%.*s/v1/chat/completions", (int)blen, base);
    } else {
        snprintf(out_url, out_cap, "%.*s/chat/completions", (int)blen, base);
    }
}

static char*
build_structured_request_json(const ai_vision_structured_req_t* req,
                              const char*                       driver,
                              const char*                       model,
                              const ai_vision_image_t*          parsed_imgs,
                              size_t*                           out_len)
{
    bool          is_anthropic = (driver && strcmp(driver, "anthropic") == 0);
    int           max_tokens = (req->max_tokens > 0) ? req->max_tokens : 4096;
    double        temperature = (req->temperature >= 0.0) ? req->temperature : 0.1;
    csilk_json_t* req_obj = csilk_json_object();
    csilk_json_t* messages = csilk_json_array();
    csilk_json_t* user_msg = csilk_json_object();
    csilk_json_t* parts = csilk_json_array();
    if (!req_obj || !messages || !user_msg || !parts) {
        csilk_json_free(parts);
        csilk_json_free(user_msg);
        csilk_json_free(messages);
        csilk_json_free(req_obj);
        return NULL;
    }

    csilk_json_add_string(req_obj, "model", model);
    csilk_json_add_number(req_obj, "temperature", temperature);
    csilk_json_add_int(req_obj, "max_tokens", max_tokens);
    csilk_json_add_string(user_msg, "role", "user");

    if (is_anthropic) {
        for (size_t i = 0; i < req->image_count; i++) {
            char* clean_b64 = strip_b64_newlines(parsed_imgs[i].b64_data, parsed_imgs[i].b64_len);
            if (!clean_b64) {
                csilk_json_free(parts);
                csilk_json_free(user_msg);
                csilk_json_free(messages);
                csilk_json_free(req_obj);
                return NULL;
            }
            csilk_json_t* image_part = csilk_json_object();
            csilk_json_t* src_obj = csilk_json_object();
            csilk_json_add_string(image_part, "type", "image");
            csilk_json_add_string(src_obj, "type", "base64");
            csilk_json_add_string(src_obj, "media_type", parsed_imgs[i].mime);
            csilk_json_add_string(src_obj, "data", clean_b64);
            free(clean_b64);
            csilk_json_add_object(image_part, "source", src_obj);
            csilk_json_array_append(parts, image_part);
        }
        csilk_json_t* text_part = csilk_json_object();
        csilk_json_add_string(text_part, "type", "text");
        csilk_json_add_string(text_part, "text", req->prompt);
        csilk_json_array_append(parts, text_part);
    } else {
        csilk_json_t* text_part = csilk_json_object();
        csilk_json_add_string(text_part, "type", "text");
        csilk_json_add_string(text_part, "text", req->prompt);
        csilk_json_array_append(parts, text_part);

        for (size_t i = 0; i < req->image_count; i++) {
            csilk_json_t* image_part = csilk_json_object();
            csilk_json_t* image_url_obj = csilk_json_object();
            csilk_json_add_string(image_part, "type", "image_url");
            csilk_json_add_string(image_url_obj, "url", parsed_imgs[i].full_data_url);
            csilk_json_add_string(image_url_obj, "detail", "auto");
            csilk_json_add_object(image_part, "image_url", image_url_obj);
            csilk_json_array_append(parts, image_part);
        }
    }

    csilk_json_add_array(user_msg, "content", parts);
    csilk_json_array_append(messages, user_msg);
    csilk_json_add_array(req_obj, "messages", messages);

    char* json_str = csilk_json_serialize(req_obj, out_len);
    csilk_json_free(req_obj);
    return json_str;
}

int
ai_vision_call_structured(const ai_vision_structured_req_t* req,
                          char**                            out_raw_text,
                          char*                             err_buf,
                          size_t                            err_cap)
{
    if (out_raw_text) {
        *out_raw_text = NULL;
    }
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!req || !out_raw_text || !req->image_urls || req->image_count == 0 ||
        req->image_count > AI_VISION_STRUCTURED_MAX_IMAGES || !req->prompt || !req->prompt[0]) {
        set_err(err_buf, err_cap, "Invalid vision recognition request parameters (image count must be between 1 and 5)");
        return -1;
    }

    ai_vision_image_t parsed_imgs[AI_VISION_STRUCTURED_MAX_IMAGES];
    size_t            total_b64 = 0;
    for (size_t i = 0; i < req->image_count; i++) {
        if (ai_vision_parse_data_url(req->image_urls[i], &parsed_imgs[i]) != 0) {
            set_err(
                err_buf, err_cap, "Invalid image format or exceeds size limit; only PNG/JPEG/WebP/GIF are supported");
            return -1;
        }
        if (parsed_imgs[i].b64_len > AI_VISION_STRUCTURED_MAX_TOTAL_B64_BYTES - total_b64) {
            set_err(err_buf, err_cap, "Total size of multiple images exceeds the 25MB limit");
            return -1;
        }
        total_b64 += parsed_imgs[i].b64_len;
    }

    ai_config_t*   cfg = ai_config_acquire();
    ai_provider_t* prov = NULL;
    if (cfg && cfg->provider_count > 0) {
        if (req->provider_override && req->provider_override[0]) {
            prov = ai_config_find_provider(cfg, req->provider_override);
        }
        if (!prov) {
            prov = ai_config_default_provider(cfg);
        }
    }

    const char* driver = "openai";
    if (prov) {
        driver = ai_provider_resolve_driver(prov);
    } else if (req->provider_override && req->provider_override[0]) {
        driver = ai_model_resolve_driver(req->provider_override, NULL);
    }
    bool is_anthropic = (driver && strcmp(driver, "anthropic") == 0);
    bool is_ollama = (driver && strcmp(driver, "ollama") == 0);

    ai_privacy_mode_t eff_pm = ai_privacy_mode_effective(
        ai_privacy_mode_from_env(),
        ai_privacy_mode_parse(cfg ? cfg->privacy_mode : NULL),
        AI_PRIVACY_FULL);
    /* Determine whether it is a local Ollama based on the actual base_url rather than the driver string:
     * Public Ollama endpoints must not be treated as local to allow uploading original images */
    bool local_ollama = prov && ai_provider_is_local_ollama(prov);
    if (eff_pm == AI_PRIVACY_RATIO_ONLY && !local_ollama) {
        if (cfg) {
            ai_config_release(cfg);
        }
        set_err(err_buf,
                err_cap,
                "Sending original images to cloud LLMs is forbidden in ratio-only privacy mode; switch to local Ollama or adjust the privacy mode");
        return -1;
    }

    ai_vision_structured_hook_fn hook = atomic_load(&g_structured_hook);
    if (hook) {
        if (cfg) {
            ai_config_release(cfg);
        }
        return hook(req, out_raw_text, err_buf, err_cap);
    }

    char resolved_key[512] = {0};
    bool has_key =
        (prov && ai_provider_resolve_api_key(prov, resolved_key, sizeof(resolved_key)) == 0);
    if (!prov || (!is_ollama && !has_key)) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        if (cfg) {
            ai_config_release(cfg);
        }
        set_err(err_buf, err_cap, "No available AI vision model provider or API key configured");
        return -1;
    }

    const char* model = req->model_override;
    if (!model || !model[0]) {
        model = (cfg && cfg->default_model[0] != '\0')
                    ? cfg->default_model
                    : (prov->models && prov->model_count > 0 ? prov->models[0] : "gpt-4o-mini");
    }

    char url[1024] = {0};
    build_structured_endpoint_url(prov, driver, url, sizeof(url));

    char resolve_entry[320] = {0};
    bool allow_local = ai_provider_allow_local(driver);
    if (mf_http_validate_and_resolve_url(
            url, sizeof(url), allow_local, mf_http_env_has_proxy(), resolve_entry, sizeof(resolve_entry)) != 0) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        if (cfg) {
            ai_config_release(cfg);
        }
        set_err(err_buf, err_cap, "Vision model endpoint URL validation failed");
        return -1;
    }

    size_t req_len = 0;
    char*  req_json = build_structured_request_json(req, driver, model, parsed_imgs, &req_len);
    if (!req_json) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        if (cfg) {
            ai_config_release(cfg);
        }
        set_err(err_buf, err_cap, "Failed to construct the vision model request");
        return -1;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        free(req_json);
        if (cfg) {
            ai_config_release(cfg);
        }
        set_err(err_buf, err_cap, "Failed to initialize the network client");
        return -1;
    }

    struct curl_slist* headers = curl_slist_append(NULL, "Content-Type: application/json");
    if (is_anthropic) {
        char key_hdr[600];
        snprintf(key_hdr, sizeof(key_hdr), "x-api-key: %s", resolved_key);
        headers = curl_slist_append(headers, key_hdr);
        headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
        explicit_bzero(key_hdr, sizeof(key_hdr));
    } else if (has_key && resolved_key[0] != '\0') {
        char auth_hdr[600];
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", resolved_key);
        headers = curl_slist_append(headers, auth_hdr);
        explicit_bzero(auth_hdr, sizeof(auth_hdr));
    }
    explicit_bzero(resolved_key, sizeof(resolved_key));

    char* initial_buf = malloc(16384);
    if (!initial_buf) {
        curl_easy_cleanup(curl);
        curl_slist_free_all(headers);
        free(req_json);
        if (cfg) {
            ai_config_release(cfg);
        }
        set_err(err_buf, err_cap, "Out of memory while receiving the recognition response");
        return -1;
    }
    initial_buf[0] = '\0';
    mf_curl_buf_t resp_buf = {
        .data = initial_buf, .size = 0, .cap = 16384, .max_bytes = MF_CURL_MAX_4MB};

    long               timeout = (req->timeout_sec > 0) ? (long)req->timeout_sec : 90L;
    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req_json);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)req_len);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mf_curl_bounded_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);

    CURLcode curl_rc = curl_easy_perform(curl);
    long     http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(req_json);

    if (curl_rc != CURLE_OK || !resp_buf.data || resp_buf.size == 0 || http_code >= 400) {
        if (err_buf && err_cap > 0) {
            if (curl_rc != CURLE_OK) {
                snprintf(err_buf, err_cap, "Vision model network request failed: %s", curl_easy_strerror(curl_rc));
            } else {
                snprintf(err_buf, err_cap, "Vision model returned unexpected HTTP status %ld", http_code);
            }
        }
        free(resp_buf.data);
        if (cfg) {
            ai_config_release(cfg);
        }
        return -1;
    }

    char* ai_content = ai_vision_extract_response_text(driver, resp_buf.data);
    free(resp_buf.data);
    if (cfg) {
        ai_config_release(cfg);
    }

    if (!ai_content || !ai_content[0]) {
        free(ai_content);
        set_err(err_buf, err_cap, "Vision model did not return a valid text recognition result");
        return -1;
    }

    *out_raw_text = ai_content;
    return 0;
}

char*
ai_vision_extract_json_block(const char* raw)
{
    if (!raw || !raw[0]) {
        return NULL;
    }

    while (*raw && isspace((unsigned char)*raw)) {
        raw++;
    }

    if (strncmp(raw, "```", 3) == 0) {
        const char* p = raw + 3;
        while (*p && *p != '\n') {
            p++;
        }
        if (*p == '\n') {
            p++;
        }
        const char* end = strstr(p, "```");
        if (end && end > p) {
            size_t len = (size_t)(end - p);
            char*  res = malloc(len + 1);
            if (res) {
                memcpy(res, p, len);
                res[len] = '\0';
                return res;
            }
        }
    }

    const char* start = strchr(raw, '{');
    const char* end = strrchr(raw, '}');
    if (start && end && end > start) {
        size_t len = (size_t)(end - start + 1);
        char*  res = malloc(len + 1);
        if (res) {
            memcpy(res, start, len);
            res[len] = '\0';
            return res;
        }
    }

    return strdup(raw);
}
