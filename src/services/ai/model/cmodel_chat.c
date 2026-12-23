#include "services/ai/model/cmodel_chat.h"

#include "common/sse_async.h"
#include "csilk/core/json/json.h"
#include "csilk/core/security.h"

#include <cmodel/cmodel.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    AI_CMODEL_DEFAULT_CONNECT_CAP_MS = 5000,
    AI_CMODEL_POLL_SLICE_MS = 25,
};

typedef struct {
    const char*   name;
    cm_protocol_t protocol;
    const char*   default_base_url;
    const char*   default_model;
    const char*   options_ns;
    bool          require_api_key;
    bool          require_non_empty_key;
} ai_cmodel_spec_t;

typedef struct {
    char*        model;
    int          timeout_ms;
    cm_client_t* client;
} ai_cmodel_entry_t;

struct ai_cmodel_client {
    const ai_cmodel_spec_t* spec;
    char*                   base_url;
    char*                   api_key;
    pthread_mutex_t         mu;
    ai_cmodel_entry_t*      entries;
    size_t                  entry_count;
    size_t                  entry_cap;
};

typedef struct {
    const csilk_ai_chat_request_t* req;
    csilk_ai_chat_response_t*      res;
    volatile bool*                 cancel_token;
    bool                           stream;
    bool                           done;
    bool                           cancelled;
    bool                           oom;
    cm_status_t                    status;
    size_t                         content_len;
    size_t                         reasoning_len;
    char*                          err_msg;
} ai_cmodel_call_ctx_t;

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

static bool
is_chat_cancelled(volatile bool* cancel_token)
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

static char*
dup_cm_view(cm_str_view_t v)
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

static bool
append_cm_view(char** buf, size_t* len, cm_str_view_t chunk)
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

static char*
format_cm_error(cm_status_t status, const cm_error_t* err)
{
    const char* status_str = cm_status_str(status);
    char*       msg = err ? dup_cm_view(err->message) : NULL;
    char*       pcode = err ? dup_cm_view(err->provider_code) : NULL;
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

static cm_role_t
map_role(const char* role)
{
    if (!role) {
        return CM_ROLE_USER;
    }
    if (strcmp(role, "system") == 0) {
        return CM_ROLE_SYSTEM;
    }
    if (strcmp(role, "developer") == 0) {
        return CM_ROLE_DEVELOPER;
    }
    if (strcmp(role, "assistant") == 0) {
        return CM_ROLE_ASSISTANT;
    }
    if (strcmp(role, "tool") == 0) {
        return CM_ROLE_TOOL;
    }
    return CM_ROLE_USER;
}

static cm_tool_choice_t
map_tool_choice(const char* tool_choice)
{
    cm_tool_choice_t tc = {
        .type = CM_TOOL_CHOICE_AUTO,
        .function_name = {NULL, 0},
    };
    if (!tool_choice || !tool_choice[0] || strcmp(tool_choice, "auto") == 0) {
        return tc;
    }
    if (strcmp(tool_choice, "none") == 0) {
        tc.type = CM_TOOL_CHOICE_NONE;
        return tc;
    }
    if (strcmp(tool_choice, "required") == 0) {
        tc.type = CM_TOOL_CHOICE_REQUIRED;
        return tc;
    }
    tc.type = CM_TOOL_CHOICE_NAMED;
    tc.function_name = cm_str_from_cstr(tool_choice);
    return tc;
}

static char*
build_provider_options_json(const ai_cmodel_spec_t* spec, const csilk_ai_chat_request_t* req)
{
    bool need_opts = (req->user && req->user[0]) ||
                     (req->reasoning_effort && req->reasoning_effort[0]) ||
                     req->has_enable_thinking || req->chat_template_kwargs != NULL;
    if (!need_opts || !spec->options_ns) {
        return NULL;
    }

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* ns = csilk_json_object();
    if (!root || !ns) {
        csilk_json_free(root);
        csilk_json_free(ns);
        return NULL;
    }

    if (req->user && req->user[0]) {
        csilk_json_add_string(ns, "user", req->user);
    }
    if (req->reasoning_effort && req->reasoning_effort[0]) {
        csilk_json_add_string(ns, "reasoning_effort", req->reasoning_effort);
    }
    if (req->has_enable_thinking) {
        if (spec->protocol == CM_PROTOCOL_OLLAMA) {
            csilk_json_add_bool(ns, "think", req->enable_thinking);
        } else if (spec->protocol == CM_PROTOCOL_DASHSCOPE) {
            csilk_json_add_bool(ns, "enable_thinking", req->enable_thinking);
        }
    }
    if (req->chat_template_kwargs ||
        (req->has_enable_thinking && spec->protocol != CM_PROTOCOL_OLLAMA &&
         spec->protocol != CM_PROTOCOL_DASHSCOPE)) {
        csilk_json_t* ctk = req->chat_template_kwargs
                                ? csilk_json_copy((csilk_json_t*)req->chat_template_kwargs)
                                : csilk_json_object();
        if (!ctk) {
            csilk_json_free(ns);
            csilk_json_free(root);
            return NULL;
        }
        if (req->has_enable_thinking && spec->protocol != CM_PROTOCOL_OLLAMA &&
            spec->protocol != CM_PROTOCOL_DASHSCOPE) {
            csilk_json_add_bool(ctk, "enable_thinking", req->enable_thinking);
        }
        csilk_json_add_object(ns, "chat_template_kwargs", ctk);
    }

    csilk_json_add_object(root, spec->options_ns, ns);
    char* out = csilk_json_serialize(root, NULL);
    csilk_json_free(root);
    return out;
}

static bool
append_tool_call(csilk_ai_chat_response_t* res, const cm_tool_call_t* src)
{
    if (!res || !src) {
        return false;
    }
    size_t                idx = res->tool_call_count;
    csilk_ai_tool_call_t* ncalls =
        (csilk_ai_tool_call_t*)realloc(res->tool_calls, (idx + 1) * sizeof(*ncalls));
    if (!ncalls) {
        return false;
    }
    res->tool_calls = ncalls;
    memset(&res->tool_calls[idx], 0, sizeof(res->tool_calls[idx]));

    res->tool_calls[idx].id = src->id.data && src->id.len > 0 ? dup_cm_view(src->id) : strdup("");
    res->tool_calls[idx].name =
        src->name.data && src->name.len > 0 ? dup_cm_view(src->name) : strdup("");
    res->tool_calls[idx].arguments = src->arguments_json.data && src->arguments_json.len > 0
                                         ? dup_cm_view(src->arguments_json)
                                         : strdup("{}");
    if (!res->tool_calls[idx].id || !res->tool_calls[idx].name || !res->tool_calls[idx].arguments) {
        free(res->tool_calls[idx].id);
        free(res->tool_calls[idx].name);
        free(res->tool_calls[idx].arguments);
        return false;
    }
    res->tool_call_count = idx + 1;
    return true;
}

static int
copy_sync_response(const cm_chat_response_t* cm_resp, csilk_ai_chat_response_t* res)
{
    const cm_message_t* msg = cm_chat_response_get_message(cm_resp);
    if (msg) {
        size_t content_len = 0;
        size_t reasoning_len = 0;
        for (size_t i = 0; i < msg->part_count; i++) {
            const cm_content_part_t* p = &msg->parts[i];
            if (p->type == CM_PART_TEXT || p->type == CM_PART_JSON || p->type == CM_PART_REFUSAL) {
                if (!append_cm_view(&res->content, &content_len, p->as.text)) {
                    return -1;
                }
            } else if (p->type == CM_PART_THINKING) {
                if (!append_cm_view(&res->reasoning_content, &reasoning_len, p->as.thinking.text)) {
                    return -1;
                }
            }
        }
        for (size_t i = 0; i < msg->tool_call_count; i++) {
            if (!append_tool_call(res, &msg->tool_calls[i])) {
                return -1;
            }
        }
    }

    const cm_usage_t* u = cm_chat_response_get_usage(cm_resp);
    if (u && u->available) {
        res->prompt_tokens = u->input_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->input_tokens;
        res->completion_tokens =
            u->output_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->output_tokens;
        res->total_tokens = u->total_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->total_tokens;
    }
    return 0;
}

static cm_stream_action_t
on_stream_event(const cm_event_t* event, void* userdata)
{
    ai_cmodel_call_ctx_t* acc = (ai_cmodel_call_ctx_t*)userdata;
    if (!event || !acc || !acc->res) {
        return CM_STREAM_CONTINUE;
    }
    if (is_chat_cancelled(acc->cancel_token)) {
        acc->cancelled = true;
        return CM_STREAM_STOP;
    }

    switch (event->type) {
    case CM_EVENT_TEXT_DELTA:
    case CM_EVENT_CONTENT_DELTA: {
        cm_str_view_t tv = event->as.text;
        if (tv.data && tv.len > 0) {
            if (!append_cm_view(&acc->res->content, &acc->content_len, tv)) {
                acc->oom = true;
                return CM_STREAM_STOP;
            }
            if (acc->req && acc->req->on_chunk) {
                char* tmp = dup_cm_view(tv);
                if (!tmp) {
                    acc->oom = true;
                    return CM_STREAM_STOP;
                }
                acc->req->on_chunk(tmp, acc->req->user_data);
                free(tmp);
                if (is_chat_cancelled(acc->cancel_token)) {
                    acc->cancelled = true;
                    return CM_STREAM_STOP;
                }
            }
        }
        break;
    }
    case CM_EVENT_THINKING_DELTA: {
        cm_str_view_t tv = event->as.text;
        if (tv.data && tv.len > 0) {
            if (!append_cm_view(&acc->res->reasoning_content, &acc->reasoning_len, tv)) {
                acc->oom = true;
                return CM_STREAM_STOP;
            }
            if (acc->req && acc->req->on_reasoning_chunk) {
                char* tmp = dup_cm_view(tv);
                if (!tmp) {
                    acc->oom = true;
                    return CM_STREAM_STOP;
                }
                acc->req->on_reasoning_chunk(tmp, acc->req->user_data);
                free(tmp);
                if (is_chat_cancelled(acc->cancel_token)) {
                    acc->cancelled = true;
                    return CM_STREAM_STOP;
                }
            }
        }
        break;
    }
    case CM_EVENT_TOOL_CALL_READY:
        if (!append_tool_call(acc->res, &event->as.tool_call)) {
            acc->oom = true;
            return CM_STREAM_STOP;
        }
        break;
    case CM_EVENT_USAGE: {
        const cm_usage_t* u = &event->as.usage;
        if (u->available) {
            acc->res->prompt_tokens =
                u->input_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->input_tokens;
            acc->res->completion_tokens =
                u->output_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->output_tokens;
            acc->res->total_tokens =
                u->total_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->total_tokens;
        }
        break;
    }
    default:
        break;
    }

    return CM_STREAM_CONTINUE;
}

static void
on_async_done(cm_request_t*             request,
              cm_status_t               status,
              const cm_chat_response_t* response,
              const cm_error_t*         error,
              void*                     userdata)
{
    (void)request;
    ai_cmodel_call_ctx_t* acc = (ai_cmodel_call_ctx_t*)userdata;
    if (!acc) {
        return;
    }
    acc->done = true;
    acc->status = status;

    if (status == CM_ERR_CANCELLED) {
        acc->cancelled = true;
    }
    if (!acc->stream && status == CM_OK && response && acc->res) {
        if (copy_sync_response(response, acc->res) != 0) {
            acc->oom = true;
        }
    } else if (status != CM_OK && !acc->err_msg) {
        acc->err_msg = format_cm_error(status, error);
    }
}

int
ai_cmodel_client_chat(ai_cmodel_client_t*            client,
                      const csilk_ai_chat_request_t* req,
                      csilk_ai_chat_response_t*      res,
                      volatile bool*                 cancel_token)
{
    if (!client || !req || !res) {
        return -1;
    }
    if (is_chat_cancelled(cancel_token)) {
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
        res->error_message = format_cm_error(rc, &err);
        cm_error_cleanup(&err);
        return -1;
    }

    cm_message_t*      cm_msgs = NULL;
    cm_content_part_t* cm_parts = NULL;
    cm_tool_call_t*    cm_msg_tcs = NULL;
    cm_tool_t*         cm_tools = NULL;
    char**             schema_strs = NULL;
    cm_str_view_t*     stop_views = NULL;
    char*              prov_opts = NULL;
    cm_request_t*      cm_req_handle = NULL;
    int                ret = -1;

    ai_cmodel_call_ctx_t acc = {
        .req = req,
        .res = res,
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

    if (req->message_count > 0) {
        if (!req->messages) {
            res->error_message = strdup("Invalid messages array");
            goto cleanup;
        }
        cm_msgs = (cm_message_t*)calloc(req->message_count, sizeof(*cm_msgs));
        cm_parts = (cm_content_part_t*)calloc(req->message_count, sizeof(*cm_parts));
        if (!cm_msgs || !cm_parts) {
            res->error_message = strdup("Out of memory allocating chat messages");
            goto cleanup;
        }

        size_t total_msg_tcs = 0;
        for (size_t i = 0; i < req->message_count; i++) {
            if (req->messages[i].tool_calls && req->messages[i].tool_call_count > 0) {
                total_msg_tcs += req->messages[i].tool_call_count;
            }
        }
        if (total_msg_tcs > 0) {
            cm_msg_tcs = (cm_tool_call_t*)calloc(total_msg_tcs, sizeof(*cm_msg_tcs));
            if (!cm_msg_tcs) {
                res->error_message = strdup("Out of memory allocating message tool calls");
                goto cleanup;
            }
        }

        size_t tc_offset = 0;
        for (size_t i = 0; i < req->message_count; i++) {
            const csilk_ai_message_t* src = &req->messages[i];
            cm_message_init(&cm_msgs[i], map_role(src->role));
            if (src->content) {
                cm_content_part_init(&cm_parts[i], CM_PART_TEXT);
                cm_parts[i].as.text = cm_str_from_cstr(src->content);
                cm_msgs[i].parts = &cm_parts[i];
                cm_msgs[i].part_count = 1;
            }
            if (src->tool_call_id) {
                cm_msgs[i].tool_call_id = cm_str_from_cstr(src->tool_call_id);
            }
            if (cm_msg_tcs && src->tool_calls && src->tool_call_count > 0) {
                cm_tool_call_t* dst_tcs = &cm_msg_tcs[tc_offset];
                for (size_t j = 0; j < src->tool_call_count; j++) {
                    dst_tcs[j].id = cm_str_from_cstr(src->tool_calls[j].id);
                    dst_tcs[j].name = cm_str_from_cstr(src->tool_calls[j].name);
                    dst_tcs[j].arguments_json = src->tool_calls[j].arguments
                                                    ? cm_str_from_cstr(src->tool_calls[j].arguments)
                                                    : CM_STR_LIT("{}");
                }
                cm_msgs[i].tool_calls = dst_tcs;
                cm_msgs[i].tool_call_count = src->tool_call_count;
                tc_offset += src->tool_call_count;
            }
        }
    }

    if (req->tool_count > 0 && req->tools) {
        cm_tools = (cm_tool_t*)calloc(req->tool_count, sizeof(*cm_tools));
        schema_strs = (char**)calloc(req->tool_count, sizeof(*schema_strs));
        if (!cm_tools || !schema_strs) {
            res->error_message = strdup("Out of memory allocating chat tools");
            goto cleanup;
        }
        for (size_t i = 0; i < req->tool_count; i++) {
            cm_tool_init(&cm_tools[i]);
            cm_tools[i].name = cm_str_from_cstr(req->tools[i].function.name);
            if (req->tools[i].function.description) {
                cm_tools[i].description = cm_str_from_cstr(req->tools[i].function.description);
            }
            if (req->tools[i].function.parameters_json) {
                schema_strs[i] = csilk_json_serialize(
                    (csilk_json_t*)req->tools[i].function.parameters_json, NULL);
                if (!schema_strs[i]) {
                    res->error_message = strdup("Failed to serialize tool schema JSON");
                    goto cleanup;
                }
                cm_tools[i].parameters_json_schema = cm_str_from_cstr(schema_strs[i]);
            } else {
                cm_tools[i].parameters_json_schema =
                    CM_STR_LIT("{\"type\":\"object\",\"properties\":{}}");
            }
        }
    }

    cm_chat_request_t cm_req;
    cm_chat_request_init(&cm_req);
    cm_req.model_id = cm_str_from_cstr(model);
    cm_req.messages = cm_msgs;
    cm_req.message_count = req->message_count;
    cm_req.tools = cm_tools;
    cm_req.tool_count = req->tools ? req->tool_count : 0;
    cm_req.tool_choice = map_tool_choice(req->tool_choice);

    cm_generation_options_init(&cm_req.options);
    if (req->temperature > 0.0) {
        cm_req.options.has_temperature = true;
        cm_req.options.temperature = req->temperature;
    }
    if (req->top_p > 0.0) {
        cm_req.options.has_top_p = true;
        cm_req.options.top_p = req->top_p;
    }
    if (req->max_tokens > 0) {
        cm_req.options.has_max_output_tokens = true;
        cm_req.options.max_output_tokens = req->max_tokens;
    }
    if (req->presence_penalty != 0.0) {
        cm_req.options.has_presence_penalty = true;
        cm_req.options.presence_penalty = req->presence_penalty;
    }
    if (req->frequency_penalty != 0.0) {
        cm_req.options.has_frequency_penalty = true;
        cm_req.options.frequency_penalty = req->frequency_penalty;
    }
    if (req->stop && req->stop_count > 0) {
        stop_views = (cm_str_view_t*)calloc(req->stop_count, sizeof(*stop_views));
        if (!stop_views) {
            res->error_message = strdup("Out of memory allocating stop sequences");
            goto cleanup;
        }
        for (size_t i = 0; i < req->stop_count; i++) {
            stop_views[i] = cm_str_from_cstr(req->stop[i]);
        }
        cm_req.options.stop_sequences = stop_views;
        cm_req.options.stop_sequence_count = req->stop_count;
    }

    prov_opts = build_provider_options_json(client->spec, req);
    if (prov_opts) {
        cm_req.provider_options_json = cm_str_from_cstr(prov_opts);
    }

    if (is_chat_cancelled(cancel_token)) {
        res->error_message = strdup("Execution cancelled by client");
        goto cleanup;
    }

    if (req->stream) {
        rc = cm_chat_stream_async(
            cm_client, &cm_req, on_stream_event, on_async_done, &acc, &cm_req_handle, &err);
    } else {
        rc = cm_chat_async(cm_client, &cm_req, on_async_done, &acc, &cm_req_handle, &err);
    }

    if (rc != CM_OK) {
        if (acc.cancelled || rc == CM_ERR_CANCELLED || is_chat_cancelled(cancel_token)) {
            res->error_message = strdup("Execution cancelled by client");
        } else {
            res->error_message = format_cm_error(rc, &err);
        }
        goto cleanup;
    }

    bool cancel_sent = false;
    while (!acc.done) {
        if (!cancel_sent && is_chat_cancelled(cancel_token)) {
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
                acc.err_msg = format_cm_error(prc, &err);
            }
            break;
        }
        if (!acc.done && active == 0) {
            break;
        }
    }

    if (acc.cancelled || acc.status == CM_ERR_CANCELLED || is_chat_cancelled(cancel_token)) {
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
        res->error_message = acc.err_msg ? acc.err_msg : format_cm_error(acc.status, &err);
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
    free(prov_opts);
    free(stop_views);
    if (schema_strs) {
        for (size_t i = 0; i < req->tool_count; i++) {
            free(schema_strs[i]);
        }
        free(schema_strs);
    }
    free(cm_tools);
    free(cm_msg_tcs);
    free(cm_parts);
    free(cm_msgs);
    cm_error_cleanup(&err);
    return ret;
}
