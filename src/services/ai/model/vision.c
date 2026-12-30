#include "services/ai/model/vision_priv.h"
#include "services/ai/model/provider.h"
#include "common/http_safety.h"
#include "common/sse_async.h"
#include "csilk/csilk.h"
#include <curl/curl.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
vision_cancel_xfer_cb(void*      clientp,
                      curl_off_t dltotal,
                      curl_off_t dlnow,
                      curl_off_t ultotal,
                      curl_off_t ulnow)
{
    (void)clientp;
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    return mf_sse_async_current_is_closed() ? 1 : 0;
}

/* Vision request timeout: 60s default; overridable via PICO_AGENT_VISION_TIMEOUT_MS
 * (same convention as PICO_AGENT_AI_HTTP_TIMEOUT_MS) so slow links / large
 * payloads can be accommodated without a rebuild. Bounded to [5s, 600s]. */
static long
vision_request_timeout_s(void)
{
    const char* env = getenv("PICO_AGENT_VISION_TIMEOUT_MS");
    if (env && env[0]) {
        long v = atol(env);
        if (v >= 5000L && v <= 600000L) {
            return v / 1000L;
        }
    }
    return 60L;
}

static void
build_vision_endpoint_url(const ai_provider_t* prov,
                          const char*          driver,
                          char*                out_url,
                          size_t               out_sz)
{
    bool        is_anthropic = (driver && strcmp(driver, "anthropic") == 0);
    const char* base = prov->base_url;
    if (!base || !base[0]) {
        base = is_anthropic ? "https://api.anthropic.com/v1" : "https://api.openai.com/v1";
    }

    size_t blen = strlen(base);
    while (blen > 0 && (base[blen - 1] == '/' || isspace((unsigned char)base[blen - 1]))) {
        blen--;
    }

    if (is_anthropic) {
        if (strstr(base, "/messages")) {
            snprintf(out_url, out_sz, "%.*s", (int)blen, base);
            return;
        }
        if (strncmp(base, "https://api.anthropic.com", 25) == 0 && !strstr(base, "/v1")) {
            snprintf(out_url, out_sz, "%.*s/v1/messages", (int)blen, base);
            return;
        }
    } else {
        if (strstr(base, "/chat/completions")) {
            snprintf(out_url, out_sz, "%.*s", (int)blen, base);
            return;
        }
        if (strncmp(base, "https://api.openai.com", 22) == 0 && !strstr(base, "/v1")) {
            snprintf(out_url, out_sz, "%.*s/v1/chat/completions", (int)blen, base);
            return;
        }
    }

    if (ai_model_build_chat_url(prov, out_url, out_sz) != 0) {
        snprintf(out_url, out_sz, "%.*s", (int)blen, base);
    }
}

int
ai_vision_analyze_images_ex(const ai_provider_t* prov,
                            const char*          model,
                            const char*          user_prompt,
                            const char* const*   data_urls,
                            int                  image_count,
                            ai_privacy_mode_t    privacy_mode,
                            bool                 coding_mode,
                            ai_vision_result_t*  out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));

    /* Under AI_PRIVACY_RATIO_ONLY, sending the original image to a non-local Ollama endpoint is forbidden */
    if (privacy_mode == AI_PRIVACY_RATIO_ONLY && !ai_provider_is_local_ollama(prov)) {
        snprintf(out_res->error, sizeof(out_res->error), "Sending original images to non-local vision models is forbidden in privacy mode");
        return -1;
    }

    if (!prov || !data_urls || image_count <= 0 || image_count > AI_VISION_MAX_IMAGES) {
        snprintf(out_res->error, sizeof(out_res->error), "Invalid image attachment parameter");
        return -1;
    }

    ai_vision_image_t parsed[AI_VISION_MAX_IMAGES];
    for (int i = 0; i < image_count; i++) {
        if (ai_vision_parse_data_url(data_urls[i], &parsed[i]) != 0) {
            snprintf(out_res->error,
                     sizeof(out_res->error),
                     "Image #%d has an unsupported format or exceeds the size limit",
                     i + 1);
            return -1;
        }
    }

    const char* driver = ai_provider_resolve_driver(prov);
    bool        is_ollama = (strcmp(driver, "ollama") == 0);
    bool        is_anthropic = (strcmp(driver, "anthropic") == 0);

    char resolved_key[512] = {0};
    bool has_key = (ai_provider_resolve_api_key(prov, resolved_key, sizeof(resolved_key)) == 0);
    if (!is_ollama && !has_key) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        snprintf(out_res->error,
                 sizeof(out_res->error),
                 "The current model provider has no API key configured; image vision understanding cannot run");
        return -1;
    }

    char url[1024] = {0};
    build_vision_endpoint_url(prov, driver, url, sizeof(url));

    char resolve_entry[320] = {0};
    if (mf_http_validate_and_resolve_url(url,
                                         sizeof(url),
                                         ai_provider_allow_local(driver),
                                         mf_http_env_has_proxy(),
                                         resolve_entry,
                                         sizeof(resolve_entry)) != 0) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        snprintf(out_res->error,
                 sizeof(out_res->error),
                 "Target model endpoint failed security validation (SSRF blocked)");
        return -1;
    }

    const char* use_model = model;
    if (!use_model || !use_model[0]) {
        use_model = (prov->models && prov->model_count > 0 && prov->models[0] && prov->models[0][0])
                        ? prov->models[0]
                        : (is_anthropic ? "claude-3-5-sonnet-latest" : "gpt-4o-mini");
    }

    size_t req_len = 0;
    char*  req_json = ai_vision_priv_build_request_json_internal(
        driver, use_model, user_prompt, parsed, image_count, privacy_mode, coding_mode, &req_len);
    if (!req_json) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        snprintf(out_res->error, sizeof(out_res->error), "Failed to construct the multimodal vision request");
        return -1;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        explicit_bzero(resolved_key, sizeof(resolved_key));
        free(req_json);
        snprintf(out_res->error, sizeof(out_res->error), "Failed to initialize the HTTP client");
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

    mf_curl_buf_t resp_buf = {
        .data = malloc(16384), .size = 0, .cap = 16384, .max_bytes = MF_CURL_MAX_4MB};
    if (!resp_buf.data) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        free(req_json);
        snprintf(out_res->error, sizeof(out_res->error), "Failed to allocate the response buffer");
        return -1;
    }
    resp_buf.data[0] = '\0';

    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req_json);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)req_len);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mf_curl_bounded_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, vision_request_timeout_s());
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, vision_cancel_xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, NULL);

    CURLcode curl_rc = curl_easy_perform(curl);
    long     http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(req_json);

    if (curl_rc != CURLE_OK) {
        free(resp_buf.data);
        snprintf(out_res->error,
                 sizeof(out_res->error),
                 "Vision model request failed (%s)",
                 curl_easy_strerror(curl_rc));
        return -1;
    }
    if (http_code >= 400 || !resp_buf.data || resp_buf.size == 0) {
        free(resp_buf.data);
        if (http_code >= 400) {
            snprintf(out_res->error,
                     sizeof(out_res->error),
                     "Current model returned HTTP %ld (may not support multimodal image input)",
                     http_code);
        } else {
            snprintf(out_res->error, sizeof(out_res->error), "Vision model returned an empty response");
        }
        return -1;
    }

    char* extracted = ai_vision_extract_response_text(driver, resp_buf.data);
    free(resp_buf.data);
    if (!extracted || !extracted[0]) {
        free(extracted);
        snprintf(out_res->error, sizeof(out_res->error), "Failed to extract image recognition text from the model response");
        return -1;
    }

    char* sanitized = ai_vision_sanitize_output_text(extracted, privacy_mode);
    free(extracted);
    if (!sanitized) {
        snprintf(out_res->error, sizeof(out_res->error), "Failed to redact the vision recognition result");
        return -1;
    }
    out_res->text = sanitized;
    out_res->image_count = image_count;
    return 0;
}

int
ai_vision_analyze_images(const ai_provider_t* prov,
                         const char*          model,
                         const char*          user_prompt,
                         const char* const*   data_urls,
                         int                  image_count,
                         ai_privacy_mode_t    privacy_mode,
                         ai_vision_result_t*  out_res)
{
    return ai_vision_analyze_images_ex(
        prov, model, user_prompt, data_urls, image_count, privacy_mode, false, out_res);
}

void
ai_vision_result_free(ai_vision_result_t* res)
{
    if (!res) {
        return;
    }
    free(res->text);
    res->text = NULL;
    res->error[0] = '\0';
    res->image_count = 0;
}
