#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_helpers.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t s_plan_cb_lock = PTHREAD_MUTEX_INITIALIZER;

/* -------------------------------------------------------------------------- */
/* Tool 7: update_plan                                                        */
/* -------------------------------------------------------------------------- */

static bool
is_valid_plan_status(const char* s)
{
    return s && (strcmp(s, "pending") == 0 || strcmp(s, "in_progress") == 0 ||
                 strcmp(s, "completed") == 0);
}

char*
coding_tool_exec_update_plan(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const csilk_json_t* plan_arr = csilk_json_get_array(args, "plan");
    if (!plan_arr || !csilk_json_is_array(plan_arr)) {
        return ai_tool_json_error("plan must be an array of {step, status}", 0);
    }
    const char*   explanation = csilk_json_get_string(args, "explanation");
    size_t        n = csilk_json_array_size(plan_arr);
    int           completed = 0;
    int           in_progress = 0;
    int           pending = 0;
    csilk_json_t* norm_plan = csilk_json_array();

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(plan_arr, i);
        if (!item || !csilk_json_is_object(item)) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error("each plan item must be an object with step and status", 0);
        }
        const char* step = csilk_json_get_string(item, "step");
        const char* status = csilk_json_get_string(item, "status");
        if (!step || !step[0]) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error("plan item step must be a non-empty string", 0);
        }
        if (!is_valid_plan_status(status)) {
            csilk_json_free(norm_plan);
            return ai_tool_json_error(
                "plan item status must be pending, in_progress, or completed", 0);
        }
        if (strcmp(status, "completed") == 0) {
            completed++;
        } else if (strcmp(status, "in_progress") == 0) {
            in_progress++;
        } else {
            pending++;
        }
        csilk_json_t* ni = csilk_json_object();
        csilk_json_add_string(ni, "step", step);
        csilk_json_add_string(ni, "status", status);
        csilk_json_array_append(norm_plan, ni);
    }

    csilk_json_t* payload = csilk_json_object();
    if (explanation && explanation[0]) {
        csilk_json_add_string(payload, "explanation", explanation);
    }
    csilk_json_add_array(payload, "plan", norm_plan);
    size_t plen = 0;
    char*  pjson = csilk_json_serialize(payload, &plen);
    csilk_json_free(payload);

    if (ctx && ctx->on_plan_update && pjson) {
        pthread_mutex_lock(&s_plan_cb_lock);
        ctx->on_plan_update(ctx->tool_call_id, pjson, ctx->callback_udata);
        pthread_mutex_unlock(&s_plan_cb_lock);
    }
    free(pjson);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_number(res, "steps", (double)n);
    csilk_json_add_number(res, "completed", (double)completed);
    csilk_json_add_number(res, "in_progress", (double)in_progress);
    csilk_json_add_number(res, "pending", (double)pending);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 11: view_image                                                        */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_view_image(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* prompt = csilk_json_get_string(args, "prompt");
    if (!rel_path || !rel_path[0]) {
        return ai_tool_json_error("path is required", 0);
    }
    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               rel_path,
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid image path", 0);
    }
    const char* paths[1] = {resolved};
    char*       analysis = NULL;
    if (coding_image_analyze_files(paths,
                                   1,
                                   prompt,
                                   ctx->provider_id,
                                   ctx->model_name,
                                   &analysis,
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
        free(analysis);
        return ai_tool_json_error(err_buf[0] ? err_buf : "image analysis failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "path", make_relative_display(ctx->workspace_root, resolved));
    csilk_json_add_string(res, "analysis", analysis ? analysis : "");
    free(analysis);
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 13: request_user_input                                                */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_request_user_input(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    const csilk_json_t* questions = args ? csilk_json_get_array(args, "questions") : NULL;
    if (!questions || !csilk_json_is_array(questions) || csilk_json_array_size(questions) == 0) {
        return ai_tool_json_error("questions array (1..3 items) is required", 0);
    }
    size_t n = csilk_json_array_size(questions);
    if (n > 3) {
        return ai_tool_json_error("at most 3 questions are allowed per request_user_input call", 0);
    }

    csilk_json_t* norm_q = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* q = csilk_json_array_get(questions, i);
        if (!q || !csilk_json_is_object(q)) {
            csilk_json_free(norm_q);
            return ai_tool_json_error("each question must be an object", 0);
        }
        const char* qtext = csilk_json_get_string(q, "question");
        if (!qtext || !qtext[0]) {
            csilk_json_free(norm_q);
            return ai_tool_json_error("each question requires a non-empty 'question' field", 0);
        }
        const char* qid = csilk_json_get_string(q, "id");
        char        auto_id[16];
        if (!qid || !qid[0]) {
            snprintf(auto_id, sizeof(auto_id), "q%zu", i + 1);
            qid = auto_id;
        }
        const char* header = csilk_json_get_string(q, "header");
        csilk_json_t* nq = csilk_json_object();
        csilk_json_add_string(nq, "id", qid);
        csilk_json_add_string(nq, "header", (header && header[0]) ? header : qid);
        csilk_json_add_string(nq, "question", qtext);
        const csilk_json_t* opts = csilk_json_get_array(q, "options");
        if (opts && csilk_json_is_array(opts)) {
            csilk_json_t* nopts = csilk_json_array();
            size_t on = csilk_json_array_size(opts);
            for (size_t oi = 0; oi < on && oi < 6; oi++) {
                const csilk_json_t* o = csilk_json_array_get(opts, oi);
                if (!o || !csilk_json_is_object(o)) {
                    continue;
                }
                const char* label = csilk_json_get_string(o, "label");
                if (!label || !label[0]) {
                    continue;
                }
                const char* desc = csilk_json_get_string(o, "description");
                csilk_json_t* no = csilk_json_object();
                csilk_json_add_string(no, "label", label);
                csilk_json_add_string(no, "description", desc ? desc : "");
                csilk_json_array_append(nopts, no);
            }
            csilk_json_add_array(nq, "options", nopts);
        }
        csilk_json_array_append(norm_q, nq);
    }

    if (!ctx || ctx->subagent_depth > 0 || !ctx->on_user_input_request) {
        csilk_json_free(norm_q);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "non_interactive", true);
        csilk_json_add_string(
            res,
            "error",
            "request_user_input is unavailable in non-interactive mode; proceed with a sensible default");
        return ai_tool_json_serialize_free(res);
    }

    csilk_json_t* payload = csilk_json_object();
    csilk_json_add_array(payload, "questions", norm_q);
    size_t qlen = 0;
    char*  qjson = csilk_json_serialize(payload, &qlen);
    csilk_json_free(payload);
    if (!qjson) {
        return ai_tool_json_error("out of memory serializing questions", 0);
    }

    char* elicit_content = NULL;
    coding_hook_elicit_action_t eact = coding_hooks_run_elicitation(
        ctx->workspace_root, "request_user_input", "Interactive user input requested", qjson, &elicit_content);
    if (eact == CODING_HOOK_ELICIT_DECLINE || eact == CODING_HOOK_ELICIT_CANCEL) {
        free(elicit_content);
        free(qjson);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "cancelled", true);
        csilk_json_add_string(res, "error", "elicitation declined by hook");
        return ai_tool_json_serialize_free(res);
    }
    if (eact == CODING_HOOK_ELICIT_ACCEPT && elicit_content && elicit_content[0]) {
        free(qjson);
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_t* parsed = csilk_json_parse(elicit_content);
        if (parsed) {
            csilk_json_add_object(res, "answers", parsed);
        } else {
            csilk_json_add_string(res, "answers", elicit_content);
        }
        free(elicit_content);
        return ai_tool_json_serialize_free(res);
    }
    free(elicit_content);

    coding_hooks_run_notification(
        ctx->workspace_root, "", "elicitation_dialog", "request_user_input", "Waiting for user input");

    char ans_buf[4096] = {0};
    int  rc = ctx->on_user_input_request(
        ctx->tool_call_id, qjson, ans_buf, sizeof(ans_buf), ctx->callback_udata);
    free(qjson);

    if (rc != 0) {
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", false);
        csilk_json_add_bool(res, "cancelled", true);
        csilk_json_add_string(res, "error", "user cancelled input");
        return ai_tool_json_serialize_free(res);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_t* parsed = csilk_json_parse(ans_buf);
    if (parsed) {
        csilk_json_add_object(res, "answers", parsed);
    } else {
        csilk_json_add_string(res, "answers", ans_buf);
    }
    return ai_tool_json_serialize_free(res);
}

/* -------------------------------------------------------------------------- */
/* Tool 14-15: list_mcp_resources / read_mcp_resource                         */
/* -------------------------------------------------------------------------- */

char*
coding_tool_exec_list_mcp_resources(const ai_tool_t*         tool,
                        const ai_tool_context_t* ctx,
                        const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    char        err_buf[256] = {0};
    char*       res = coding_local_mcp_list_resources(
        ctx ? ctx->workspace_root : NULL, server, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to list MCP resources", 0);
    }
    return res;
}

char*
coding_tool_exec_list_mcp_resource_templates(const ai_tool_t*         tool,
                                             const ai_tool_context_t* ctx,
                                             const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    char        err_buf[256] = {0};
    char*       res = coding_local_mcp_list_resource_templates(
        ctx ? ctx->workspace_root : NULL, server, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to list MCP resource templates", 0);
    }
    return res;
}

char*
coding_tool_exec_read_mcp_resource(const ai_tool_t*         tool,
                       const ai_tool_context_t* ctx,
                       const csilk_json_t*      args)
{
    (void)tool;
    const char* server = args ? csilk_json_get_string(args, "server") : NULL;
    const char* uri = args ? csilk_json_get_string(args, "uri") : NULL;
    if (!server || !server[0] || !uri || !uri[0]) {
        return ai_tool_json_error("server and uri are required", 0);
    }
    char  err_buf[256] = {0};
    char* res = coding_local_mcp_read_resource(
        ctx ? ctx->workspace_root : NULL, server, uri, err_buf, sizeof(err_buf));
    if (!res) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "failed to read MCP resource", 0);
    }
    return res;
}
