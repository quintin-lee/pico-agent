#include "services/ai/model/cmodel_chat_priv.h"

#include "csilk/core/json/json.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

static void
copy_str_view_to_buf(cm_str_view_t v, char* out, size_t cap)
{
    if (!out || cap == 0 || !v.data || v.len == 0) {
        return;
    }
    size_t n = v.len < cap - 1 ? v.len : cap - 1;
    memcpy(out, v.data, n);
    out[n] = '\0';
}

static char*
build_provider_options_json(const ai_cmodel_spec_t*        spec,
                            const csilk_ai_chat_request_t* req,
                            const ai_cmodel_chat_ext_t*    ext)
{
    if (!spec || !req || !spec->options_ns) {
        return NULL;
    }
    bool has_cache_key = (ext && ext->enable_prompt_cache && ext->prompt_cache_key &&
                          ext->prompt_cache_key[0]);
    bool has_prev_resp = (spec->protocol == CM_PROTOCOL_OPENAI_RESPONSES && ext &&
                          ext->previous_response_id && ext->previous_response_id[0]);
    bool has_store = (spec->protocol == CM_PROTOCOL_OPENAI_RESPONSES && ext && ext->responses_store);
    bool has_anth_cache = (spec->protocol == CM_PROTOCOL_ANTHROPIC && ext && ext->enable_prompt_cache);
    bool has_service_tier =
        (spec->protocol == CM_PROTOCOL_OPENAI_RESPONSES ||
         spec->protocol == CM_PROTOCOL_OPENAI_CHAT) &&
        ext && ext->service_tier && ext->service_tier[0] &&
        strcasecmp(ext->service_tier, "auto") != 0 &&
        strcasecmp(ext->service_tier, "default") != 0;
    bool has_verbosity =
        (spec->protocol == CM_PROTOCOL_OPENAI_RESPONSES) &&
        ext && ext->text_verbosity && ext->text_verbosity[0] &&
        strcasecmp(ext->text_verbosity, "default") != 0 &&
        strcasecmp(ext->text_verbosity, "auto") != 0;
    bool has_rsummary =
        (spec->protocol == CM_PROTOCOL_OPENAI_RESPONSES) &&
        ext && ext->reasoning_summary && ext->reasoning_summary[0] &&
        strcasecmp(ext->reasoning_summary, "none") != 0;

    bool need_opts = (req->user && req->user[0]) ||
                     (req->reasoning_effort && req->reasoning_effort[0]) ||
                     req->has_enable_thinking || req->chat_template_kwargs != NULL ||
                     has_cache_key || has_prev_resp || has_store || has_anth_cache ||
                     has_service_tier || has_verbosity || has_rsummary;
    if (!need_opts) {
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
    if (spec->protocol == CM_PROTOCOL_OPENAI_RESPONSES) {
        bool has_effort = (req->reasoning_effort && req->reasoning_effort[0]);
        if (has_effort || has_rsummary) {
            csilk_json_t* reasoning = csilk_json_object();
            if (reasoning) {
                if (has_effort) {
                    csilk_json_add_string(reasoning, "effort", req->reasoning_effort);
                }
                if (ext && ext->reasoning_summary && ext->reasoning_summary[0]) {
                    if (strcasecmp(ext->reasoning_summary, "none") != 0) {
                        csilk_json_add_string(reasoning, "summary", ext->reasoning_summary);
                    }
                } else if (has_effort) {
                    csilk_json_add_string(reasoning, "summary", "auto");
                }
                csilk_json_add_object(ns, "reasoning", reasoning);
            }
        }
    } else if (req->reasoning_effort && req->reasoning_effort[0]) {
        csilk_json_add_string(ns, "reasoning_effort", req->reasoning_effort);
    }
    if (has_verbosity) {
        csilk_json_t* text_obj = csilk_json_object();
        if (text_obj) {
            csilk_json_add_string(text_obj, "verbosity", ext->text_verbosity);
            csilk_json_add_object(ns, "text", text_obj);
        }
    }
    if (has_service_tier) {
        const char* wire_tier = (strcasecmp(ext->service_tier, "fast") == 0)
                                    ? "priority"
                                    : ext->service_tier;
        csilk_json_add_string(ns, "service_tier", wire_tier);
    }
    if (has_cache_key &&
        (spec->protocol == CM_PROTOCOL_OPENAI_RESPONSES ||
         spec->protocol == CM_PROTOCOL_OPENAI_CHAT)) {
        csilk_json_add_string(ns, "prompt_cache_key", ext->prompt_cache_key);
    }
    if (has_prev_resp) {
        csilk_json_add_string(ns, "previous_response_id", ext->previous_response_id);
    }
    if (has_store) {
        csilk_json_add_bool(ns, "store", true);
    }
    if (has_anth_cache) {
        csilk_json_t* cc = csilk_json_object();
        if (cc) {
            csilk_json_add_string(cc, "type", "ephemeral");
            csilk_json_add_object(ns, "cache_control", cc);
        }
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

char*
ai_cmodel_build_provider_options_json(const char*                    driver_name,
                                      const csilk_ai_chat_request_t* req,
                                      const ai_cmodel_chat_ext_t*    ext)
{
    const ai_cmodel_spec_t* spec = ai_cmodel_priv_find_spec(driver_name);
    if (!spec || !req) {
        return NULL;
    }
    return build_provider_options_json(spec, req, ext);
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

    res->tool_calls[idx].id = src->id.data && src->id.len > 0 ? ai_cmodel_priv_dup_view(src->id) : strdup("");
    res->tool_calls[idx].name =
        src->name.data && src->name.len > 0 ? ai_cmodel_priv_dup_view(src->name) : strdup("");
    res->tool_calls[idx].arguments = src->arguments_json.data && src->arguments_json.len > 0
                                         ? ai_cmodel_priv_dup_view(src->arguments_json)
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
copy_sync_response(const cm_chat_response_t* cm_resp,
                   csilk_ai_chat_response_t* res,
                   ai_cmodel_chat_ext_t*     ext)
{
    const cm_message_t* msg = cm_chat_response_get_message(cm_resp);
    if (msg) {
        size_t content_len = 0;
        size_t reasoning_len = 0;
        for (size_t i = 0; i < msg->part_count; i++) {
            const cm_content_part_t* p = &msg->parts[i];
            if (p->type == CM_PART_TEXT || p->type == CM_PART_JSON || p->type == CM_PART_REFUSAL) {
                if (!ai_cmodel_priv_append_view(&res->content, &content_len, p->as.text)) {
                    return -1;
                }
            } else if (p->type == CM_PART_THINKING) {
                if (!ai_cmodel_priv_append_view(&res->reasoning_content, &reasoning_len, p->as.thinking.text)) {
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
        if (ext) {
            ext->usage_available = true;
            ext->cached_tokens =
                u->cached_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->cached_tokens;
            ext->reasoning_tokens =
                u->reasoning_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->reasoning_tokens;
        }
    }
    if (ext) {
        copy_str_view_to_buf(
            cm_chat_response_get_request_id(cm_resp), ext->response_id, sizeof(ext->response_id));
    }
    return 0;
}

cm_stream_action_t
ai_cmodel_priv_on_stream_event(const cm_event_t* event, void* userdata)
{
    ai_cmodel_call_ctx_t* acc = (ai_cmodel_call_ctx_t*)userdata;
    if (!event || !acc || !acc->res) {
        return CM_STREAM_CONTINUE;
    }
    if (ai_cmodel_priv_is_cancelled(acc->cancel_token)) {
        acc->cancelled = true;
        return CM_STREAM_STOP;
    }

    if (acc->ext && event->request_id.data && event->request_id.len > 0 && !acc->ext->response_id[0]) {
        copy_str_view_to_buf(event->request_id, acc->ext->response_id, sizeof(acc->ext->response_id));
    }

    switch (event->type) {
    case CM_EVENT_TEXT_DELTA:
    case CM_EVENT_CONTENT_DELTA: {
        cm_str_view_t tv = event->as.text;
        if (tv.data && tv.len > 0) {
            if (!ai_cmodel_priv_append_view(&acc->res->content, &acc->content_len, tv)) {
                acc->oom = true;
                return CM_STREAM_STOP;
            }
            if (acc->req && acc->req->on_chunk) {
                char* tmp = ai_cmodel_priv_dup_view(tv);
                if (!tmp) {
                    acc->oom = true;
                    return CM_STREAM_STOP;
                }
                acc->req->on_chunk(tmp, acc->req->user_data);
                free(tmp);
                if (ai_cmodel_priv_is_cancelled(acc->cancel_token)) {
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
            if (!ai_cmodel_priv_append_view(&acc->res->reasoning_content, &acc->reasoning_len, tv)) {
                acc->oom = true;
                return CM_STREAM_STOP;
            }
            if (acc->req && acc->req->on_reasoning_chunk) {
                char* tmp = ai_cmodel_priv_dup_view(tv);
                if (!tmp) {
                    acc->oom = true;
                    return CM_STREAM_STOP;
                }
                acc->req->on_reasoning_chunk(tmp, acc->req->user_data);
                free(tmp);
                if (ai_cmodel_priv_is_cancelled(acc->cancel_token)) {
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
            if (acc->ext) {
                acc->ext->usage_available = true;
                acc->ext->cached_tokens =
                    u->cached_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->cached_tokens;
                acc->ext->reasoning_tokens =
                    u->reasoning_tokens > (uint64_t)INT_MAX ? INT_MAX : (int)u->reasoning_tokens;
            }
        }
        break;
    }
    default:
        break;
    }

    return CM_STREAM_CONTINUE;
}

void
ai_cmodel_priv_on_async_done(cm_request_t*             request,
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
        if (copy_sync_response(response, acc->res, acc->ext) != 0) {
            acc->oom = true;
        }
    } else if (status != CM_OK && !acc->err_msg) {
        acc->err_msg = ai_cmodel_priv_format_error(status, error);
    }
}


int
ai_cmodel_priv_build_request(const ai_cmodel_spec_t*        spec,
                             const char*                    model,
                             const csilk_ai_chat_request_t* req,
                             const ai_cmodel_chat_ext_t*    ext,
                             cm_chat_request_t*             out_cm_req,
                             ai_cmodel_req_buf_t*           out_buf,
                             char**                         out_err_msg)
{
    if (!spec || !model || !req || !out_cm_req || !out_buf) {
        return -1;
    }
    memset(out_buf, 0, sizeof(*out_buf));

    if (req->message_count > 0) {
        if (!req->messages) {
            if (out_err_msg) *out_err_msg = strdup("Invalid messages array");
            return -1;
        }
        out_buf->cm_msgs = (cm_message_t*)calloc(req->message_count, sizeof(*out_buf->cm_msgs));
        out_buf->cm_parts = (cm_content_part_t*)calloc(req->message_count, sizeof(*out_buf->cm_parts));
        if (!out_buf->cm_msgs || !out_buf->cm_parts) {
            if (out_err_msg) *out_err_msg = strdup("Out of memory allocating chat messages");
            return -1;
        }

        size_t total_msg_tcs = 0;
        for (size_t i = 0; i < req->message_count; i++) {
            if (req->messages[i].tool_calls && req->messages[i].tool_call_count > 0) {
                total_msg_tcs += req->messages[i].tool_call_count;
            }
        }
        if (total_msg_tcs > 0) {
            out_buf->cm_msg_tcs = (cm_tool_call_t*)calloc(total_msg_tcs, sizeof(*out_buf->cm_msg_tcs));
            if (!out_buf->cm_msg_tcs) {
                if (out_err_msg) *out_err_msg = strdup("Out of memory allocating message tool calls");
                return -1;
            }
        }

        size_t tc_offset = 0;
        for (size_t i = 0; i < req->message_count; i++) {
            const csilk_ai_message_t* src = &req->messages[i];
            cm_message_init(&out_buf->cm_msgs[i], map_role(src->role));
            if (src->content) {
                cm_content_part_init(&out_buf->cm_parts[i], CM_PART_TEXT);
                out_buf->cm_parts[i].as.text = cm_str_from_cstr(src->content);
                out_buf->cm_msgs[i].parts = &out_buf->cm_parts[i];
                out_buf->cm_msgs[i].part_count = 1;
            }
            if (src->tool_call_id) {
                out_buf->cm_msgs[i].tool_call_id = cm_str_from_cstr(src->tool_call_id);
            }
            if (out_buf->cm_msg_tcs && src->tool_calls && src->tool_call_count > 0) {
                cm_tool_call_t* dst_tcs = &out_buf->cm_msg_tcs[tc_offset];
                for (size_t j = 0; j < src->tool_call_count; j++) {
                    dst_tcs[j].id = cm_str_from_cstr(src->tool_calls[j].id);
                    dst_tcs[j].name = cm_str_from_cstr(src->tool_calls[j].name);
                    dst_tcs[j].arguments_json = src->tool_calls[j].arguments
                                                    ? cm_str_from_cstr(src->tool_calls[j].arguments)
                                                    : CM_STR_LIT("{}");
                }
                out_buf->cm_msgs[i].tool_calls = dst_tcs;
                out_buf->cm_msgs[i].tool_call_count = src->tool_call_count;
                tc_offset += src->tool_call_count;
            }
        }
    }

    if (req->tool_count > 0 && req->tools) {
        out_buf->cm_tools = (cm_tool_t*)calloc(req->tool_count, sizeof(*out_buf->cm_tools));
        out_buf->schema_strs = (char**)calloc(req->tool_count, sizeof(*out_buf->schema_strs));
        if (out_buf->schema_strs) { out_buf->schema_count = req->tool_count; }
        if (!out_buf->cm_tools || !out_buf->schema_strs) {
            if (out_err_msg) *out_err_msg = strdup("Out of memory allocating chat tools");
            return -1;
        }
        for (size_t i = 0; i < req->tool_count; i++) {
            cm_tool_init(&out_buf->cm_tools[i]);
            out_buf->cm_tools[i].name = cm_str_from_cstr(req->tools[i].function.name);
            if (req->tools[i].function.description) {
                out_buf->cm_tools[i].description = cm_str_from_cstr(req->tools[i].function.description);
            }
            if (req->tools[i].function.parameters_json) {
                out_buf->schema_strs[i] = csilk_json_serialize(
                    (csilk_json_t*)req->tools[i].function.parameters_json, NULL);
                if (!out_buf->schema_strs[i]) {
                    if (out_err_msg) *out_err_msg = strdup("Failed to serialize tool schema JSON");
                    return -1;
                }
                out_buf->cm_tools[i].parameters_json_schema = cm_str_from_cstr(out_buf->schema_strs[i]);
            } else {
                out_buf->cm_tools[i].parameters_json_schema =
                    CM_STR_LIT("{\"type\":\"object\",\"properties\":{}}");
            }
        }
    }

    cm_chat_request_init(out_cm_req);
    out_cm_req->model_id = cm_str_from_cstr(model);
    out_cm_req->messages = out_buf->cm_msgs;
    out_cm_req->message_count = req->message_count;
    out_cm_req->tools = out_buf->cm_tools;
    out_cm_req->tool_count = req->tools ? req->tool_count : 0;
    out_cm_req->tool_choice = map_tool_choice(req->tool_choice);

    cm_generation_options_init(&out_cm_req->options);
    if (req->temperature > 0.0) {
        out_cm_req->options.has_temperature = true;
        out_cm_req->options.temperature = req->temperature;
    }
    if (req->top_p > 0.0) {
        out_cm_req->options.has_top_p = true;
        out_cm_req->options.top_p = req->top_p;
    }
    if (req->max_tokens > 0) {
        out_cm_req->options.has_max_output_tokens = true;
        out_cm_req->options.max_output_tokens = req->max_tokens;
    }
    if (req->presence_penalty != 0.0) {
        out_cm_req->options.has_presence_penalty = true;
        out_cm_req->options.presence_penalty = req->presence_penalty;
    }
    if (req->frequency_penalty != 0.0) {
        out_cm_req->options.has_frequency_penalty = true;
        out_cm_req->options.frequency_penalty = req->frequency_penalty;
    }
    if (req->stop && req->stop_count > 0) {
        out_buf->stop_views = (cm_str_view_t*)calloc(req->stop_count, sizeof(*out_buf->stop_views));
        if (!out_buf->stop_views) {
            if (out_err_msg) *out_err_msg = strdup("Out of memory allocating stop sequences");
            return -1;
        }
        for (size_t i = 0; i < req->stop_count; i++) {
            out_buf->stop_views[i] = cm_str_from_cstr(req->stop[i]);
        }
        out_cm_req->options.stop_sequences = out_buf->stop_views;
        out_cm_req->options.stop_sequence_count = req->stop_count;
    }

    out_buf->prov_opts = build_provider_options_json(spec, req, ext);
    if (out_buf->prov_opts) {
        out_cm_req->provider_options_json = cm_str_from_cstr(out_buf->prov_opts);
    }


    return 0;
}

void
ai_cmodel_priv_free_request_buf(ai_cmodel_req_buf_t* buf)
{
    if (!buf) {
        return;
    }
    free(buf->prov_opts);
    free(buf->stop_views);
    if (buf->schema_strs) {
        for (size_t i = 0; i < buf->schema_count; i++) {
            free(buf->schema_strs[i]);
        }
        free(buf->schema_strs);
    }
    free(buf->cm_tools);
    free(buf->cm_msg_tcs);
    free(buf->cm_parts);
    free(buf->cm_msgs);
    memset(buf, 0, sizeof(*buf));
}
