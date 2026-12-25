#include "services/ai/model/cmodel_chat_priv.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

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
