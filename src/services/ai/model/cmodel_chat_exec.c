#include "services/ai/model/cmodel_chat_internal_priv.h"

#include "csilk/core/security.h"

#include <stdlib.h>
#include <string.h>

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
    cm_client_t* cm_client =
        ai_cmodel_priv_get_or_create_cm_client(client, model, req->timeout_ms, &err, &rc);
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
