#include "services/ai/model/cmodel_chat_internal_priv.h"

#include "common/sse_async.h"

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
        /* CM_ERR_NO_MEMORY here surfaces to the retry loop as "NoMemory",
         * indistinguishable from a real allocation failure. The SDK currently
         * provisions a 1024-byte credential buffer (verified by disassembly);
         * report the actionable cause instead so operators know the key is
         * too long rather than the process being out of memory. */
        return CM_ERR_INVALID_ARGUMENT;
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

cm_client_t*
ai_cmodel_priv_get_or_create_cm_client(ai_cmodel_client_t* st,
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
        /* Phase-separated stream-idle (stall) timeout: keep inter-token stall
         * detection prompt instead of waiting out the whole request budget.
         * Default to 45s (cmodel's idle cap), or the request total if smaller;
         * override with PICO_AGENT_STREAM_IDLE_TIMEOUT_MS (clamped 1000..600000).
         * A stalled stream then errors promptly and loop_chat_with_retry
         * retries it (loop_is_timeout_error_msg). */
        int64_t stream_idle_ms = timeout_ms < 45000 ? timeout_ms : 45000;
        const char* idle_env = getenv("PICO_AGENT_STREAM_IDLE_TIMEOUT_MS");
        if (idle_env && idle_env[0]) {
            long idle_v = atol(idle_env);
            if (idle_v >= 1000 && idle_v <= 600000) {
                stream_idle_ms = idle_v;
            }
        }
        ep.stream_idle_timeout_ms = stream_idle_ms > timeout_ms ? timeout_ms : stream_idle_ms;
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
