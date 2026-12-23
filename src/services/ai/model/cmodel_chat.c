#include "services/ai/model/cmodel_chat_priv.h"

#include "common/sse_async.h"
#include "csilk/core/security.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const ai_cmodel_spec_t k_specs[] = {
    {
        .name = "openai",
        .protocol = CM_PROTOCOL_OPENAI_CHAT,
        .default_base_url = "https://api.openai.com/v1",
        .default_model = "gpt-3.5-turbo",
        .options_ns = "openai",
        .require_api_key = true,
        .require_non_empty_key = false,
    },
    {
        .name = "openai_responses",
        .protocol = CM_PROTOCOL_OPENAI_RESPONSES,
        .default_base_url = "https://api.openai.com/v1",
        .default_model = "gpt-4o",
        .options_ns = "openai_responses",
        .require_api_key = true,
        .require_non_empty_key = true,
    },
    {
        .name = "anthropic",
        .protocol = CM_PROTOCOL_ANTHROPIC,
        .default_base_url = "https://api.anthropic.com/v1",
        .default_model = "claude-3-5-sonnet-20241022",
        .options_ns = "anthropic",
        .require_api_key = true,
        .require_non_empty_key = true,
    },
    {
        .name = "claude",
        .protocol = CM_PROTOCOL_ANTHROPIC,
        .default_base_url = "https://api.anthropic.com/v1",
        .default_model = "claude-3-5-sonnet-20241022",
        .options_ns = "anthropic",
        .require_api_key = true,
        .require_non_empty_key = true,
    },
    {
        .name = "ollama",
        .protocol = CM_PROTOCOL_OLLAMA,
        .default_base_url = "http://localhost:11434",
        .default_model = "llama3",
        .options_ns = "ollama",
        .require_api_key = false,
        .require_non_empty_key = false,
    },
    {
        .name = "gemini",
        .protocol = CM_PROTOCOL_GEMINI,
        .default_base_url = "https://generativelanguage.googleapis.com",
        .default_model = "gemini-2.0-flash",
        .options_ns = "gemini",
        .require_api_key = true,
        .require_non_empty_key = true,
    },
    {
        .name = "dashscope",
        .protocol = CM_PROTOCOL_DASHSCOPE,
        .default_base_url = "https://dashscope.aliyuncs.com",
        .default_model = "qwen-plus",
        .options_ns = "dashscope",
        .require_api_key = true,
        .require_non_empty_key = true,
    },
};

static const ai_cmodel_spec_t*
find_spec(const char* driver_name)
{
    if (!driver_name || !driver_name[0]) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(k_specs) / sizeof(k_specs[0]); i++) {
        if (strcmp(k_specs[i].name, driver_name) == 0) {
            return &k_specs[i];
        }
    }
    return NULL;
}

bool
ai_cmodel_driver_supported(const char* driver_name)
{
    return find_spec(driver_name) != NULL;
}

bool
ai_cmodel_priv_is_cancelled(volatile bool* cancel_token)
{
    if (cancel_token && *cancel_token) {
        return true;
    }
    if (mf_sse_async_current_is_closed()) {
        if (cancel_token) {
            *cancel_token = true;
        }
        return true;
    }
    return false;
}

static void
scrub_and_free(char* s)
{
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    if (len > 0) {
        explicit_bzero(s, len);
    }
    free(s);
}

char*
ai_cmodel_priv_dup_view(cm_str_view_t v)
{
    if (!v.data || v.len == 0) {
        return NULL;
    }
    char* out = (char*)malloc(v.len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, v.data, v.len);
    out[v.len] = '\0';
    return out;
}

bool
ai_cmodel_priv_append_view(char** buf, size_t* len, cm_str_view_t chunk)
{
    if (!chunk.data || chunk.len == 0) {
        return true;
    }
    if (chunk.len > SIZE_MAX - *len - 1) {
        return false;
    }
    char* nb = (char*)realloc(*buf, *len + chunk.len + 1);
    if (!nb) {
        return false;
    }
    memcpy(nb + *len, chunk.data, chunk.len);
    *len += chunk.len;
    nb[*len] = '\0';
    *buf = nb;
    return true;
}

static bool
cmodel_url_allowed(const char* url)
{
    if (!url || !url[0]) {
        return false;
    }
    const char* strict = getenv("CSILK_STRICT_SSRF");
    bool        allow_private = !(strict && strcmp(strict, "1") == 0);
    return csilk_security_url_is_ssrf_safe(url, allow_private);
}

char*
ai_cmodel_priv_format_error(cm_status_t status, const cm_error_t* err)
{
    const char* status_str = cm_status_str(status);
    char*       msg = err ? ai_cmodel_priv_dup_view(err->message) : NULL;
    char*       pcode = err ? ai_cmodel_priv_dup_view(err->provider_code) : NULL;
    long        http_status = err ? err->http_status : 0;

    size_t cap = 128 + (msg ? strlen(msg) : 0) + (pcode ? strlen(pcode) : 0);
    char*  out = (char*)malloc(cap);
    if (!out) {
        free(msg);
        free(pcode);
        return NULL;
    }

    if (http_status > 0 && msg && pcode) {
        snprintf(out, cap, "HTTP %ld (%s/%s): %s", http_status, status_str, pcode, msg);
    } else if (http_status > 0 && msg) {
        snprintf(out, cap, "HTTP %ld (%s): %s", http_status, status_str, msg);
    } else if (msg) {
        snprintf(out, cap, "%s: %s", status_str, msg);
    } else if (http_status > 0) {
        snprintf(out, cap, "HTTP %ld (%s)", http_status, status_str);
    } else {
        snprintf(out, cap, "%s", status_str);
    }

    free(msg);
    free(pcode);
    return out;
}

static cm_status_t
cmodel_cred_provider(void*         userdata,
                     cm_str_view_t endpoint_id,
                     char*         out_buf,
                     size_t        buf_cap,
                     size_t*       out_len)
{
    (void)endpoint_id;
    const ai_cmodel_client_t* st = (const ai_cmodel_client_t*)userdata;
    if (!out_buf || !out_len) {
        return CM_ERR_INVALID_ARGUMENT;
    }
    if (!st || !st->api_key || !st->api_key[0]) {
        *out_len = 0;
        return CM_OK;
    }
    size_t len = strlen(st->api_key);
    if (len > buf_cap) {
        return CM_ERR_NO_MEMORY;
    }
    memcpy(out_buf, st->api_key, len);
    *out_len = len;
    return CM_OK;
}

ai_cmodel_client_t*
ai_cmodel_client_create(const char* driver_name, const char* api_key, const char* base_url)
{
    const ai_cmodel_spec_t* spec = find_spec(driver_name);
    if (!spec) {
        return NULL;
    }
    if (spec->require_api_key && !api_key) {
        return NULL;
    }
    if (spec->require_non_empty_key && (!api_key || !api_key[0])) {
        return NULL;
    }

    ai_cmodel_client_t* st = (ai_cmodel_client_t*)calloc(1, sizeof(*st));
    if (!st) {
        return NULL;
    }
    st->spec = spec;
    st->base_url = strdup((base_url && base_url[0]) ? base_url : spec->default_base_url);
    if (!st->base_url) {
        free(st);
        return NULL;
    }
    if (api_key) {
        st->api_key = strdup(api_key);
        if (!st->api_key) {
            free(st->base_url);
            free(st);
            return NULL;
        }
    }
    if (pthread_mutex_init(&st->mu, NULL) != 0) {
        scrub_and_free(st->api_key);
        free(st->base_url);
        free(st);
        return NULL;
    }
    return st;
}

void
ai_cmodel_client_destroy(ai_cmodel_client_t* client)
{
    if (!client) {
        return;
    }
    pthread_mutex_lock(&client->mu);
    for (size_t i = 0; i < client->entry_count; i++) {
        cm_client_destroy(client->entries[i].client);
        free(client->entries[i].model);
    }
    free(client->entries);
    client->entries = NULL;
    client->entry_count = 0;
    client->entry_cap = 0;
    pthread_mutex_unlock(&client->mu);

    pthread_mutex_destroy(&client->mu);
    scrub_and_free(client->api_key);
    free(client->base_url);
    free(client);
}

static cm_client_t*
get_or_create_cm_client(ai_cmodel_client_t* st,
                        const char*         model,
                        int                 timeout_ms,
                        cm_error_t*         err,
                        cm_status_t*        out_rc)
{
    *out_rc = CM_OK;
    pthread_mutex_lock(&st->mu);

    for (size_t i = 0; i < st->entry_count; i++) {
        if (st->entries[i].timeout_ms == timeout_ms && strcmp(st->entries[i].model, model) == 0) {
            cm_client_t* cached = st->entries[i].client;
            pthread_mutex_unlock(&st->mu);
            return cached;
        }
    }

    cm_client_config_t cfg;
    cm_client_config_init(&cfg);
    cfg.retry_max_attempts = 1; /* Retries and AIMD gating are owned by loop_chat_with_retry. */
    if (timeout_ms > 0) {
        cfg.retry_total_budget_ms = timeout_ms;
    }

    cm_client_t* client = cm_client_create(&cfg, err);
    if (!client) {
        *out_rc = (err && err->code != CM_OK) ? err->code : CM_ERR_NO_MEMORY;
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("default");
    ep.protocol = st->spec->protocol;
    ep.base_url = cm_str_from_cstr(st->base_url);
    if (st->api_key && st->api_key[0]) {
        ep.credential_provider = cmodel_cred_provider;
        ep.credential_userdata = st;
    }
    if (timeout_ms > 0) {
        ep.request_timeout_ms = timeout_ms;
        ep.connect_timeout_ms =
            timeout_ms < AI_CMODEL_DEFAULT_CONNECT_CAP_MS ? timeout_ms
                                                          : AI_CMODEL_DEFAULT_CONNECT_CAP_MS;
        ep.stream_idle_timeout_ms = timeout_ms;
    }

    cm_status_t rc = cm_client_add_endpoint(client, &ep, err);
    if (rc != CM_OK) {
        *out_rc = rc;
        cm_client_destroy(client);
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }

    cm_capability_bits_t caps = CM_CAP_CHAT | CM_CAP_STREAM | CM_CAP_TOOL_CALL |
                                CM_CAP_PARALLEL_TOOL | CM_CAP_JSON_MODE | CM_CAP_JSON_SCHEMA |
                                CM_CAP_REASONING;

    cm_model_config_t mcfg;
    cm_model_config_init(&mcfg);
    mcfg.id = cm_str_from_cstr(model);
    mcfg.endpoint_id = CM_STR_LIT("default");
    mcfg.remote_model = cm_str_from_cstr(model);
    mcfg.capabilities.known = caps;
    mcfg.capabilities.supported = caps;

    rc = cm_client_add_model(client, &mcfg, err);
    if (rc != CM_OK) {
        *out_rc = rc;
        cm_client_destroy(client);
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }

    rc = cm_client_start(client, err);
    if (rc != CM_OK) {
        *out_rc = rc;
        cm_client_destroy(client);
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }

    if (st->entry_count == st->entry_cap) {
        size_t ncap = st->entry_cap == 0 ? 4 : st->entry_cap * 2;
        if (ncap > SIZE_MAX / sizeof(ai_cmodel_entry_t)) {
            *out_rc = CM_ERR_NO_MEMORY;
            cm_client_destroy(client);
            pthread_mutex_unlock(&st->mu);
            return NULL;
        }
        ai_cmodel_entry_t* nentries =
            (ai_cmodel_entry_t*)realloc(st->entries, ncap * sizeof(*nentries));
        if (!nentries) {
            *out_rc = CM_ERR_NO_MEMORY;
            cm_client_destroy(client);
            pthread_mutex_unlock(&st->mu);
            return NULL;
        }
        st->entries = nentries;
        st->entry_cap = ncap;
    }

    char* model_dup = strdup(model);
    if (!model_dup) {
        *out_rc = CM_ERR_NO_MEMORY;
        cm_client_destroy(client);
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }

    st->entries[st->entry_count++] = (ai_cmodel_entry_t){
        .model = model_dup,
        .timeout_ms = timeout_ms,
        .client = client,
    };

    pthread_mutex_unlock(&st->mu);
    return client;
}


const ai_cmodel_spec_t*
ai_cmodel_priv_find_spec(const char* driver_name)
{
    return find_spec(driver_name);
}

int
ai_cmodel_client_chat(ai_cmodel_client_t*            client,
                      const csilk_ai_chat_request_t* req,
                      csilk_ai_chat_response_t*      res,
                      volatile bool*                 cancel_token)
{
    return ai_cmodel_client_chat_ex(client, req, res, NULL, cancel_token);
}

int
ai_cmodel_client_chat_ex(ai_cmodel_client_t*            client,
                         const csilk_ai_chat_request_t* req,
                         csilk_ai_chat_response_t*      res,
                         ai_cmodel_chat_ext_t*          ext,
                         volatile bool*                 cancel_token)
{
    if (!client || !req || !res) {
        return -1;
    }
    if (ext) {
        ext->cached_tokens = 0;
        ext->reasoning_tokens = 0;
        ext->usage_available = false;
        ext->response_id[0] = '\0';
    }
    if (ai_cmodel_priv_is_cancelled(cancel_token)) {
        res->error_message = strdup("Execution cancelled by client");
        return -1;
    }
    if (!cmodel_url_allowed(client->base_url)) {
        res->error_message = strdup("URL blocked by SSRF security policy");
        return -1;
    }

    const char* model = (req->model && req->model[0]) ? req->model : client->spec->default_model;

    cm_error_t err;
    cm_error_init(&err, NULL);

    cm_status_t  rc = CM_OK;
    cm_client_t* cm_client = get_or_create_cm_client(client, model, req->timeout_ms, &err, &rc);
    if (!cm_client) {
        res->error_message = ai_cmodel_priv_format_error(rc, &err);
        cm_error_cleanup(&err);
        return -1;
    }

    cm_request_t*      cm_req_handle = NULL;
    int                ret = -1;

    ai_cmodel_call_ctx_t acc = {
        .req = req,
        .res = res,
        .ext = ext,
        .cancel_token = cancel_token,
        .stream = req->stream,
        .done = false,
        .cancelled = false,
        .oom = false,
        .status = CM_OK,
        .content_len = 0,
        .reasoning_len = 0,
        .err_msg = NULL,
    };

    ai_cmodel_req_buf_t req_buf = {0};
    cm_chat_request_t   cm_req;
    if (ai_cmodel_priv_build_request(
            client->spec, model, req, ext, &cm_req, &req_buf, &res->error_message) != 0) {
        goto cleanup;
    }

    if (ai_cmodel_priv_is_cancelled(cancel_token)) {
        res->error_message = strdup("Execution cancelled by client");
        goto cleanup;
    }

    if (req->stream) {
        rc = cm_chat_stream_async(
            cm_client, &cm_req, ai_cmodel_priv_on_stream_event, ai_cmodel_priv_on_async_done, &acc, &cm_req_handle, &err);
    } else {
        rc = cm_chat_async(cm_client, &cm_req, ai_cmodel_priv_on_async_done, &acc, &cm_req_handle, &err);
    }

    if (rc != CM_OK) {
        if (acc.cancelled || rc == CM_ERR_CANCELLED || ai_cmodel_priv_is_cancelled(cancel_token)) {
            res->error_message = strdup("Execution cancelled by client");
        } else {
            res->error_message = ai_cmodel_priv_format_error(rc, &err);
        }
        goto cleanup;
    }

    bool cancel_sent = false;
    while (!acc.done) {
        if (!cancel_sent && ai_cmodel_priv_is_cancelled(cancel_token)) {
            cancel_sent = true;
            acc.cancelled = true;
            if (cm_req_handle) {
                (void)cm_request_cancel(cm_req_handle);
            }
        }
        int         active = 0;
        cm_status_t prc = cm_client_poll(cm_client, AI_CMODEL_POLL_SLICE_MS, &active, &err);
        if (prc != CM_OK) {
            if (!cancel_sent && cm_req_handle) {
                cancel_sent = true;
                (void)cm_request_cancel(cm_req_handle);
            }
            if (!acc.err_msg) {
                acc.err_msg = ai_cmodel_priv_format_error(prc, &err);
            }
            break;
        }
        if (!acc.done && active == 0) {
            break;
        }
    }

    if (acc.cancelled || acc.status == CM_ERR_CANCELLED || ai_cmodel_priv_is_cancelled(cancel_token)) {
        free(acc.err_msg);
        acc.err_msg = NULL;
        res->error_message = strdup("Execution cancelled by client");
        goto cleanup;
    }
    if (acc.oom) {
        free(acc.err_msg);
        acc.err_msg = NULL;
        res->error_message = strdup("Out of memory accumulating chat response");
        goto cleanup;
    }
    if (!acc.done || acc.status != CM_OK) {
        res->error_message = acc.err_msg ? acc.err_msg : ai_cmodel_priv_format_error(acc.status, &err);
        acc.err_msg = NULL;
        goto cleanup;
    }

    if (req->stream) {
        if (res->total_tokens == 0 && (res->prompt_tokens > 0 || res->completion_tokens > 0)) {
            res->total_tokens = res->prompt_tokens + res->completion_tokens;
        }
        if (!res->content && !res->reasoning_content && res->tool_call_count == 0) {
            res->content = strdup("");
        }
    } else if (!res->content && !res->reasoning_content && res->tool_call_count == 0) {
        res->error_message = strdup("Empty response from AI provider");
        goto cleanup;
    }

    ret = 0;

cleanup:
    if (cm_req_handle) {
        cm_request_destroy(cm_req_handle);
    }
    free(acc.err_msg);
    ai_cmodel_priv_free_request_buf(&req_buf);
    cm_error_cleanup(&err);
    return ret;
}
