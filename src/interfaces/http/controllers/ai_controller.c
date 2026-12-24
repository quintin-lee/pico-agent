#include "interfaces/http/controllers/ai_controller.h"
#include "application/ai/usecases.h"
#include "application/ai/probe_usecase.h"
#include "application/auth/usecases.h"
#include "services/ai/ai_service.h"
#include "services/ai/workflow/ai_workflow_service.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/mask.h"
#include "services/ai/policy/policy.h"
#include "application/ai/config_provider.h"
#include "common/response.h"
#include "common/ctx.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/**
 * @brief Instance administrator gate: AI global config is an instance-level shared resource, writable/probeable only by
 *        the administrator (earliest registered account)
 *
 * The read endpoint GET /api/settings/ai remains open to all logged-in users: the chat workspace (default model) and
 * ticket OCR depend on it, and the response contains no plaintext secrets (only has_api_key booleans).
 *
 * Note: base_url is allowed to point to private/local addresses - in self-hosted setups inference services like Ollama
 * are often deployed on the LAN, which is expected admin configuration, so mf_ai_rule_validate_url's private-address
 * blocking is not applied; the risk surface of probing endpoints is contained by 'instance admin only' access.
 */
static int
require_instance_admin(csilk_ctx_t* c, int64_t user_id)
{
    if (auth_usecase_is_instance_admin(db_get_pool(), user_id)) {
        return 1;
    }
    respond_error(c, 1004, "Only the instance administrator may manage AI config");
    return 0;
}

void
api_ai_models_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t*       out_data = NULL;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_models_list(&out_data, &res);
    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_chat_handler(csilk_ctx_t* c)
{
    ai_chat_handler(c);
}

void
api_ai_sessions_list_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    int64_t page = 1, page_size = 20;
    parse_page_params(c, &page, &page_size);

    csilk_json_t*       out_data = NULL;
    int64_t             total = 0;
    ai_usecase_result_t res = {0};
    int                 rc =
        ai_usecase_sessions_list(db_get_pool(), user_id, page, page_size, &out_data, &total, &res);
    if (rc == 0 && res.code == 0) {
        respond_page_ok(c, out_data, total, page, page_size);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_sessions_create_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t*           body = mf_bind_json(c);
    ai_create_session_cmd_t cmd = {
        .user_id = user_id,
        .title = csilk_json_get_string(body, "title"),
        .model = csilk_json_get_string(body, "model"),
        .provider = csilk_json_get_string(body, "provider"),
    };

    int64_t             new_id = 0;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_sessions_create(db_get_pool(), &cmd, &new_id, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        csilk_json_t* r = csilk_json_object();
        csilk_json_add_number(r, "id", (double)new_id);
        respond_ok(c, r);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_sessions_get_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    csilk_json_t*       out_data = NULL;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_sessions_get(db_get_pool(), user_id, id, &out_data, &res);
    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_sessions_update_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be valid JSON");
        return;
    }
    ai_update_session_cmd_t cmd = {
        .user_id = user_id,
        .id = id,
        .title = csilk_json_get_string(body, "title"),
        .model = csilk_json_get_string(body, "model"),
    };

    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_sessions_update(db_get_pool(), &cmd, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok_null(c);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_sessions_delete_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_sessions_delete(db_get_pool(), user_id, id, &res);
    if (rc == 0 && res.code == 0) {
        respond_ok_null(c);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_messages_list_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     session_id = parse_query_int_strict(id_str, -1);
    if (session_id <= 0) {
        respond_bad_request(c, "Missing or invalid session_id");
        return;
    }

    int64_t page = 1, page_size = 50;
    parse_page_params(c, &page, &page_size);

    csilk_json_t*       out_data = NULL;
    int64_t             total = 0;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_messages_list(
        db_get_pool(), user_id, session_id, page, page_size, &out_data, &total, &res);
    if (rc == 0 && res.code == 0) {
        respond_page_ok(c, out_data, total, page, page_size);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
ai_message_mark_action_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token)
{
    ai_usecase_mark_action_executed(pool, user_id, draft_token);
}

/**
 * @brief User confirms execution of a write operation proposed by AI
 *
 * Request body: {action_type, draft_token, ...confirm params}
 * The action runs through unified tool dispatch (policy + audit + HMAC token signature verification):
 * - Tokens are issued by propose_* tools within the user session (300s TTL, bound to a parameter hash);
 * - Parameter/token mismatch, expired token or replay -> rejected.
 */
void
api_ai_action_confirm_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    const char* action_type = csilk_json_get_string(body, "action_type");
    const char* draft_token = csilk_json_get_string(body, "draft_token");
    if (!action_type || !action_type[0] || !draft_token || !draft_token[0]) {
        csilk_json_free(body);
        respond_bad_request(c, "Missing action_type or draft_token");
        return;
    }

    char token_buf[512] = {0};
    strncpy(token_buf, draft_token, sizeof(token_buf) - 1);

    csilk_db_pool_t* pool = db_get_pool();
    const char*      tool_name = ai_tool_find_confirm_tool_by_action(action_type);
    if (!tool_name) {
        csilk_json_free(body);
        respond_bad_request(c, "Unknown action_type");
        return;
    }

    /* Pass through confirm params (excluding action_type / draft_token / session_id) and force-fill
       draft_token to prevent the model from forging parameters or tampering with session context to bypass token binding */
    int64_t session_id = db_get_int(body, "session_id");
    if (session_id > 0) {
        csilk_json_t*       sess_chk = NULL;
        ai_usecase_result_t sess_res = {0};
        if (ai_usecase_sessions_get(pool, user_id, session_id, &sess_chk, &sess_res) != 0) {
            csilk_json_free(body);
            respond_error(c, sess_res.code ? sess_res.code : 1003,
                          sess_res.message[0] ? sess_res.message : "Session not found");
            return;
        }
        csilk_json_free(sess_chk);
    }
    csilk_json_t*      args = csilk_json_object();
    ai_tool_context_t* ctx = ai_tool_context_create(pool, user_id, session_id, NULL);
    if (!ctx) {
        csilk_json_free(body);
        csilk_json_free(args);
        respond_error(c, 500, "Confirmation execution failed");
        return;
    }
    size_t bsize = csilk_json_object_size(body);
    for (size_t i = 0; i < bsize; i++) {
        const char*         key = csilk_json_object_key(body, i);
        const csilk_json_t* val = csilk_json_object_val(body, i);
        if (!key || strcmp(key, "action_type") == 0 || strcmp(key, "draft_token") == 0 ||
            strcmp(key, "session_id") == 0) {
            continue;
        }
        csilk_json_add_object(args, key, csilk_json_copy((csilk_json_t*)val));
    }
    csilk_json_add_string(args, "draft_token", token_buf);
    csilk_json_free(body);

    char* result = ai_tool_dispatch_parsed(ctx, tool_name, args);
    ai_tool_context_free(ctx);
    csilk_json_free(args);
    if (!result) {
        respond_error(c, 500, "Confirmation execution failed");
        return;
    }

    /* Tool result is {success:true,...} or {error:...}; pass it through to the frontend unchanged */
    csilk_json_t* parsed = csilk_json_parse(result);
    if (parsed) {
        if (csilk_json_get_bool(parsed, "success")) {
            ai_message_mark_action_executed(pool, user_id, token_buf);
        }
        respond_ok(c, parsed);
    } else {
        respond_error(c, 500, "Failed to parse confirmation execution result");
    }
    free(result);
}

void
api_ai_action_confirm_batch_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    {
        ai_privacy_mode_t cfg_m = AI_PRIVACY_FULL;
        ai_config_t*      acfg = ai_config_acquire();
        if (acfg) {
            cfg_m = ai_privacy_mode_parse(acfg->privacy_mode);
            ai_config_release(acfg);
        }
        ai_privacy_mode_t eff_m =
            ai_privacy_mode_effective(ai_privacy_mode_from_env(), cfg_m, AI_PRIVACY_FULL);
        if (eff_m == AI_PRIVACY_RATIO_ONLY) {
            respond_error(
                c, 1004, "AI ratio-only privacy mode is enabled; batch writes are forbidden");
            return;
        }
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    const char* draft_token = csilk_json_get_string(body, "draft_token");
    if (!draft_token || !draft_token[0]) {
        csilk_json_free(body);
        respond_bad_request(c, "Missing draft_token");
        return;
    }

    char token_buf[512] = {0};
    strncpy(token_buf, draft_token, sizeof(token_buf) - 1);

    const csilk_json_t* actions = csilk_json_get(body, "actions");
    if (!actions || !csilk_json_is_array(actions) || csilk_json_array_size(actions) == 0) {
        csilk_json_free(body);
        respond_bad_request(c, "Missing actions array");
        return;
    }

    int64_t session_id = db_get_int(body, "session_id");
    if (session_id > 0) {
        csilk_json_t*       sess_chk = NULL;
        ai_usecase_result_t sess_res = {0};
        if (ai_usecase_sessions_get(
                db_get_pool(), user_id, session_id, &sess_chk, &sess_res) != 0) {
            csilk_json_free(body);
            respond_error(c, sess_res.code ? sess_res.code : 1003,
                          sess_res.message[0] ? sess_res.message : "Session not found");
            return;
        }
        csilk_json_free(sess_chk);
    }
    ai_policy_decision_t* dec =
        ai_policy_evaluate(user_id, session_id, "confirm_batch_actions", body, AI_RISK_NO_OVERRIDE);
    if (!dec || !dec->allowed) {
        const char*       reason = (dec && dec->reason[0]) ? dec->reason : "Blocked by policy";
        ai_risk_level_t   risk = dec ? dec->risk_level : AI_RISK_HIGH;
        ai_audit_record_t rej = {
            .stage = AI_AUDIT_STAGE_REJECTION,
            .actor_id = user_id,
            .session_id = session_id,
            .risk = risk,
            .timestamp = (int64_t)time(NULL),
            .success = false,
        };
        snprintf(rej.tool, sizeof(rej.tool), "confirm_batch_actions");
        snprintf(rej.error_message,
                 sizeof(rej.error_message),
                 "%.*s",
                 (int)(sizeof(rej.error_message) - 1),
                 reason);
        snprintf(rej.result_summary, sizeof(rej.result_summary), "Blocked by AI policy");
        ai_audit_log(&rej);

        char err_copy[256];
        snprintf(err_copy, sizeof(err_copy), "%s", reason);
        ai_policy_decision_free(dec);
        csilk_json_free(body);
        respond_error(c, 1004, err_copy);
        return;
    }
    ai_risk_level_t batch_risk = dec->risk_level;
    ai_policy_decision_free(dec);

    csilk_json_t* out_data = NULL;
    int           code = 0;
    char          err_buf[256] = {0};
    int           rc = -1;
    snprintf(err_buf, sizeof(err_buf), "batch actions not implemented");
    (void)db_get_pool;
    (void)user_id;
    (void)session_id;
    (void)actions;
    (void)token_buf;
    (void)out_data;
    (void)code;
    csilk_json_free(body);

    ai_audit_record_t audit = {
        .stage = AI_AUDIT_STAGE_EXECUTION,
        .actor_id = user_id,
        .session_id = session_id,
        .risk = batch_risk,
        .timestamp = (int64_t)time(NULL),
        .success = (rc == 0 && out_data != NULL),
    };
    snprintf(audit.tool, sizeof(audit.tool), "confirm_batch_actions");
    if (!audit.success && err_buf[0]) {
        snprintf(audit.error_message,
                 sizeof(audit.error_message),
                 "%.*s",
                 (int)(sizeof(audit.error_message) - 1),
                 err_buf);
    }
    snprintf(audit.result_summary,
             sizeof(audit.result_summary),
             audit.success ? "Batch confirm executed" : "Batch confirm failed");
    ai_audit_log(&audit);

    if (rc == 0 && out_data) {
        ai_message_mark_action_executed(db_get_pool(), user_id, token_buf);
        respond_ok(c, out_data);
    } else {
        if (out_data) {
            csilk_json_free(out_data);
        }
        if (code == 1004) {
            respond_error(c, 1004, err_buf[0] ? err_buf : "Operation conflict or token already used");
        } else if (code == 1002) {
            respond_bad_request(c, err_buf[0] ? err_buf : "Invalid parameters or token tampering");
        } else {
            respond_error(c, 500, err_buf[0] ? err_buf : "Batch execution failed");
        }
    }
}

void
api_ai_settings_get_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t*       out_data = NULL;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_settings_get(&out_data, &res);
    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_settings_update_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    if (!require_instance_admin(c, user_id)) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_settings_update(db_get_pool(), body, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok_null(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_test_connection_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    if (!require_instance_admin(c, user_id)) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    csilk_json_t*       out_resp = NULL;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_test_connection(body, &out_resp, &res);
    csilk_json_free(body);

    if (rc == 0 && out_resp) {
        respond_ok(c, out_resp);
    } else {
        if (out_resp) {
            csilk_json_free(out_resp);
        }
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_fetch_models_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    if (!require_instance_admin(c, user_id)) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    csilk_json_t*       out_resp = NULL;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_fetch_models(body, &out_resp, &res);
    csilk_json_free(body);

    if (rc == 0 && out_resp) {
        respond_ok(c, out_resp);
    } else {
        if (out_resp) {
            csilk_json_free(out_resp);
        }
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_workflows_list_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t*       out_data = NULL;
    ai_usecase_result_t res = {0};
    int                 rc = ai_usecase_workflows_list(&out_data, &res);
    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_workflows_run_handler(csilk_ctx_t* c)
{
    ai_workflow_run_handler(c);
}

void
api_ai_sessions_sync_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    int64_t since = parse_query_int_strict(csilk_ctx_get_query(c, "since"), 0);
    csilk_json_t*       out_data = NULL;
    ai_usecase_result_t res = {0};
    int rc = ai_usecase_sessions_sync(db_get_pool(), user_id, since, &out_data, &res);
    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_ai_messages_sync_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    int64_t session_id = parse_query_int_strict(csilk_ctx_get_param(c, "id"), -1);
    if (session_id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }
    int64_t after_id = parse_query_int_strict(csilk_ctx_get_query(c, "after_id"), 0);

    csilk_json_t*       out_data = NULL;
    ai_usecase_result_t res = {0};
    int rc =
        ai_usecase_messages_sync(db_get_pool(), user_id, session_id, after_id, &out_data, &res);
    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
register_ai_routes(csilk_app_t* app)
{
    csilk_app_get_ext(app,
                      "/api/ai/models",
                      api_ai_models_handler,
                      NULL,
                      NULL,
                      "List AI models",
                      "Returns available models from configured providers");
    csilk_app_post_ext(app,
                       "/api/ai/chat",
                       api_ai_chat_handler,
                       NULL,
                       NULL,
                       "Chat (SSE)",
                       "Streaming chat endpoint");
    csilk_app_get_ext(
        app, "/api/ai/sessions", api_ai_sessions_list_handler, NULL, NULL, "List sessions", "");
    csilk_app_post_ext(
        app, "/api/ai/sessions", api_ai_sessions_create_handler, NULL, NULL, "Create session", "");
    /* Register the static sync route before the :id wildcard. */
    csilk_app_get_ext(app,
                      "/api/ai/sessions/sync",
                      api_ai_sessions_sync_handler,
                      NULL,
                      NULL,
                      "Sync sessions",
                      "List sessions updated since a unix timestamp");
    csilk_app_get_ext(
        app, "/api/ai/sessions/:id", api_ai_sessions_get_handler, NULL, NULL, "Get session", "");
    csilk_app_put_ext(app,
                      "/api/ai/sessions/:id",
                      api_ai_sessions_update_handler,
                      NULL,
                      NULL,
                      "Update session",
                      "");
    csilk_app_delete_ext(app,
                         "/api/ai/sessions/:id",
                         api_ai_sessions_delete_handler,
                         NULL,
                         NULL,
                         "Delete session",
                         "");
    csilk_app_get_ext(app,
                      "/api/ai/sessions/:id/messages",
                      api_ai_messages_list_handler,
                      NULL,
                      NULL,
                      "List messages",
                      "");
    csilk_app_get_ext(app,
                      "/api/ai/sessions/:id/messages/sync",
                      api_ai_messages_sync_handler,
                      NULL,
                      NULL,
                      "Sync messages",
                      "List messages with id greater than after_id");
    csilk_app_get_ext(
        app, "/api/settings/ai", api_ai_settings_get_handler, NULL, NULL, "Get AI config", "");
    csilk_app_put_ext(app,
                      "/api/settings/ai",
                      api_ai_settings_update_handler,
                      NULL,
                      NULL,
                      "Update AI config",
                      "");
    csilk_app_post_ext(app,
                       "/api/settings/ai/test",
                       api_ai_test_connection_handler,
                       NULL,
                       NULL,
                       "Test AI connection",
                       "Tests connectivity to an AI provider");
    csilk_app_post_ext(app,
                       "/api/settings/ai/fetch-models",
                       api_ai_fetch_models_handler,
                       NULL,
                       NULL,
                       "Fetch AI models",
                       "Fetches available models from provider");
    csilk_app_post_ext(app,
                       "/api/ai/actions/confirm",
                       api_ai_action_confirm_handler,
                       NULL,
                       NULL,
                       "Confirm AI proposed action",
                       "Verify the draft token and execute the confirmed action");
    csilk_app_post_ext(
        app,
        "/api/ai/actions/confirm-batch",
        api_ai_action_confirm_batch_handler,
        NULL,
        NULL,
        "Confirm AI proposed batch actions",
        "Verify the composite batch draft token and execute multi-action writes atomically");
    csilk_app_get_ext(app,
                      "/api/ai/workflows",
                      api_ai_workflows_list_handler,
                      NULL,
                      NULL,
                      "List AI workflows",
                      "Returns registered workflows");
    csilk_app_post_ext(app,
                       "/api/ai/workflows/run",
                       api_ai_workflows_run_handler,
                       NULL,
                       NULL,
                       "Run AI workflow (SSE)",
                       "Streaming workflow execution");
}
