#include "interfaces/http/controllers/runner_controller.h"

#include "common/ctx.h"
#include "common/db.h"
#include "common/response.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/runner/runner_broker.h"

#include <stdlib.h>
#include <string.h>

static void
api_runners_register_handler(csilk_ctx_t* c)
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
    const char* name = csilk_json_get_string(body, "name");
    const char* hostname = csilk_json_get_string(body, "hostname");
    const char* os = csilk_json_get_string(body, "os");
    const char* ws = csilk_json_get_string(body, "workspace_root");
    const char* ws_ctx = csilk_json_get_string(body, "workspace_context");
    const char* sb_s = csilk_json_get_string(body, "sandbox_mode");
    const char* ap_s = csilk_json_get_string(body, "approval_policy");

    ai_sandbox_mode_t    req_sb = ai_sandbox_mode_from_string(sb_s);
    ai_approval_policy_t req_ap = ai_approval_policy_from_string(ap_s);

    char runner_id[64] = {0};
    int  rc = runner_broker_register(user_id,
                                    name,
                                    hostname,
                                    os,
                                    ws,
                                    ws_ctx,
                                    req_sb,
                                    req_ap,
                                    runner_id,
                                    sizeof(runner_id));
    csilk_json_free(body);
    if (rc != 0) {
        respond_error(c, 500, "Failed to register local Runner");
        return;
    }
    ai_sandbox_mode_t eff_sb = req_sb;
    runner_info_t     info;
    if (runner_broker_get(user_id, runner_id, &info) == 0) {
        eff_sb = info.sandbox_mode;
    } else {
        ai_sandbox_mode_t max_sb = runner_broker_max_sandbox_mode();
        if (eff_sb > max_sb) {
            eff_sb = max_sb;
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "runner_id", runner_id);
    csilk_json_add_string(res, "sandbox_mode", ai_sandbox_mode_to_string(eff_sb));
    csilk_json_add_string(res, "approval_policy", ai_approval_policy_to_string(req_ap));
    respond_ok(c, res);
}

static void
api_runners_list_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* arr = runner_broker_list_for_user(user_id);
    respond_ok(c, arr);
}

static void
api_runners_delete_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* runner_id = csilk_ctx_get_param(c, "id");
    if (!runner_id || !runner_id[0]) {
        respond_bad_request(c, "Missing runner id");
        return;
    }
    if (runner_broker_unregister(user_id, runner_id) != 0) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "deleted", true);
    respond_ok(c, res);
}

static void
api_runners_poll_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* runner_id = csilk_ctx_get_param(c, "id");
    if (!runner_id || !runner_id[0]) {
        respond_bad_request(c, "Missing runner id");
        return;
    }
    int           wait_ms = 15000;
    csilk_json_t* body = mf_bind_json(c);
    if (body) {
        int64_t req_wait = db_get_int(body, "wait_ms");
        if (req_wait > 0 && req_wait <= 20000) {
            wait_ms = (int)req_wait;
        }
        csilk_json_free(body);
    }

    char* job_json = NULL;
    int   rc = runner_broker_poll_job(user_id, runner_id, wait_ms, &job_json);
    if (rc != 0) {
        free(job_json);
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    if (job_json) {
        csilk_json_t* parsed = csilk_json_parse(job_json);
        free(job_json);
        if (parsed) {
            csilk_json_add_object(res, "job", parsed);
        } else {
            csilk_json_add_null(res, "job");
        }
    } else {
        csilk_json_add_null(res, "job");
    }
    respond_ok(c, res);
}

static void
api_runners_job_result_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* runner_id = csilk_ctx_get_param(c, "id");
    const char* job_id = csilk_ctx_get_param(c, "job_id");
    if (!runner_id || !job_id) {
        respond_bad_request(c, "Missing runner id or job id");
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const char* result_json = csilk_json_get_string(body, "result_json");
    const char* output = csilk_json_get_string(body, "output");
    const char* diff_path = csilk_json_get_string(body, "diff_path");
    const char* diff_text = csilk_json_get_string(body, "diff_text");

    int rc = runner_broker_complete_job(
        user_id, runner_id, job_id, result_json, output, diff_path, diff_text);
    csilk_json_free(body);
    if (rc != 0) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    respond_ok(c, res);
}

static void
api_ai_approval_respond_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* request_id = csilk_ctx_get_param(c, "id");
    if (!request_id || !request_id[0]) {
        respond_bad_request(c, "Missing approval request id");
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const char* dec_s = csilk_json_get_string(body, "decision");
    const char* feedback = csilk_json_get_string(body, "feedback");
    int         rc = runner_approval_respond(
        user_id, request_id, ai_approval_decision_from_string(dec_s), feedback);
    csilk_json_free(body);
    if (rc != 0) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    respond_ok(c, res);
}

void
register_runner_routes(csilk_app_t* app)
{
    csilk_app_post_ext(app,
                       "/api/runners/register",
                       api_runners_register_handler,
                       NULL,
                       NULL,
                       "Register local runner",
                       "Register a local coding executor for the authenticated user");
    csilk_app_get_ext(app,
                      "/api/runners",
                      api_runners_list_handler,
                      NULL,
                      NULL,
                      "List local runners",
                      "List paired local runners owned by the authenticated user");
    csilk_app_delete_ext(app,
                         "/api/runners/:id",
                         api_runners_delete_handler,
                         NULL,
                         NULL,
                         "Unregister local runner",
                         "Remove a paired local runner");
    csilk_app_post_ext(app,
                       "/api/runners/:id/poll",
                       api_runners_poll_handler,
                       NULL,
                       NULL,
                       "Poll runner job",
                       "Long-poll for pending coding tool jobs");
    csilk_app_post_ext(app,
                       "/api/runners/:id/jobs/:job_id/result",
                       api_runners_job_result_handler,
                       NULL,
                       NULL,
                       "Submit runner job result",
                       "Complete a dispatched coding tool job");
    csilk_app_post_ext(app,
                       "/api/ai/approvals/:id/respond",
                       api_ai_approval_respond_handler,
                       NULL,
                       NULL,
                       "Respond to approval request",
                       "Allow or deny a pending coding tool approval request");
}
