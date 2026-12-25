#include "services/ai/coding/tools/coding_tools_agent_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <stdlib.h>
#include <string.h>

char*
coding_tool_exec_wait_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* id_ptrs[CODING_SUBAGENT_MAX_SLOTS];
    size_t      id_cnt = 0;

    const char* single_id = csilk_json_get_string(args, "agent_id");
    if (!single_id || !single_id[0]) {
        single_id = csilk_json_get_string(args, "id");
    }
    if (single_id && single_id[0]) {
        id_ptrs[id_cnt++] = single_id;
    }
    const csilk_json_t* arr = csilk_json_get_array(args, "agent_ids");
    if (!arr || !csilk_json_is_array(arr)) {
        arr = csilk_json_get_array(args, "ids");
    }
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n && id_cnt < CODING_SUBAGENT_MAX_SLOTS; i++) {
            const char* s = csilk_json_string_value(csilk_json_array_get(arr, i));
            if (s && s[0]) {
                id_ptrs[id_cnt++] = s;
            }
        }
    }

    bool wait_all = true;
    const csilk_json_t* wa_n = csilk_json_get(args, "wait_all");
    if (wa_n && csilk_json_is_bool(wa_n)) {
        wait_all = csilk_json_bool_value(wa_n);
    }
    int timeout_ms = (int)db_get_int(args, "timeout_ms");
    if (timeout_ms <= 0) {
        timeout_ms = 120000;
    }

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    char*                  summaries[CODING_SUBAGENT_MAX_SLOTS];
    memset(summaries, 0, sizeof(summaries));
    size_t out_cnt = 0;
    bool   timed_out = false;
    char   err_buf[256] = {0};

    if (coding_subagent_wait_cancel(id_cnt > 0 ? id_ptrs : NULL,
                                    id_cnt,
                                    wait_all,
                                    timeout_ms,
                                    infos,
                                    summaries,
                                    CODING_SUBAGENT_MAX_SLOTS,
                                    &out_cnt,
                                    &timed_out,
                                    ctx ? ctx->cancel_token : NULL,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "wait_agent failed", 0);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "timed_out", timed_out);
    csilk_json_t* agents = csilk_json_array();
    for (size_t i = 0; i < out_cnt; i++) {
        csilk_json_array_append(agents, coding_tools_agent_priv_info_to_json(&infos[i], summaries[i]));
        free(summaries[i]);
    }
    csilk_json_add_array(res, "agents", agents);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_list_agents(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    bool include_defs = args ? (csilk_json_get_bool(args, "include_defs") != 0) : false;

    coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
    size_t                 n = coding_subagent_list(infos, CODING_SUBAGENT_MAX_SLOTS);
    int                    max_c = 0, max_d = 0, def_t = 0;
    coding_subagent_get_limits(&max_c, &max_d, &def_t);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_t* agents = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_array_append(agents, coding_tools_agent_priv_info_to_json(&infos[i], NULL));
    }
    csilk_json_add_array(res, "agents", agents);

    const char* auto_mode_str =
        coding_subagent_auto_mode_to_string(coding_subagent_get_auto_mode());
    csilk_json_t* lim = csilk_json_object();
    csilk_json_add_number(lim, "max_concurrent", (double)max_c);
    csilk_json_add_number(lim, "max_depth", (double)max_d);
    csilk_json_add_number(lim, "default_max_turns", (double)def_t);
    csilk_json_add_string(lim, "auto_mode", auto_mode_str);
    csilk_json_add_object(res, "limits", lim);
    csilk_json_add_string(res, "auto_mode", auto_mode_str);

    if (include_defs) {
        coding_subagent_def_t defs[32];
        size_t                dn = coding_subagent_discover_defs(ctx->workspace_root, defs, 32);
        csilk_json_t*         darr = csilk_json_array();
        for (size_t i = 0; i < dn; i++) {
            csilk_json_t* d = csilk_json_object();
            csilk_json_add_string(d, "name", defs[i].name);
            csilk_json_add_string(d, "source", defs[i].source);
            csilk_json_add_string(d, "mode", ai_sandbox_mode_to_string(defs[i].mode));
            csilk_json_add_string(d, "description", defs[i].description);
            if (defs[i].when_to_use[0]) {
                csilk_json_add_string(d, "when_to_use", defs[i].when_to_use);
            }
            if (defs[i].triggers[0]) {
                csilk_json_add_string(d, "triggers", defs[i].triggers);
            }
            csilk_json_add_bool(d, "auto_invoke", defs[i].auto_invoke);
            if (defs[i].tools[0]) {
                csilk_json_add_string(d, "tools", defs[i].tools);
            }
            csilk_json_add_number(d, "max_turns", (double)defs[i].max_turns);
            csilk_json_array_append(darr, d);
        }
        csilk_json_add_array(res, "defs", darr);
    }
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_close_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    const char* agent_id = csilk_json_get_string(args, "agent_id");
    if (!agent_id || !agent_id[0]) {
        agent_id = csilk_json_get_string(args, "id");
    }
    if (!agent_id || !agent_id[0]) {
        return ai_tool_json_error("agent_id is required (id or 'all')", 0);
    }
    bool cancel_only = args ? (csilk_json_get_bool(args, "cancel_only") != 0) : false;
    char err_buf[256] = {0};
    int  rc = cancel_only ? coding_subagent_cancel(agent_id, err_buf, sizeof(err_buf))
                          : coding_subagent_close(agent_id, err_buf, sizeof(err_buf));
    if (rc != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "close_agent failed", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "agent_id", agent_id);
    csilk_json_add_string(res, "action", cancel_only ? "cancelled" : "closed");
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_resume_agent(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* agent_id = csilk_json_get_string(args, "id");
    if (!agent_id || !agent_id[0]) {
        agent_id = csilk_json_get_string(args, "agent_id");
    }
    if (!agent_id || !agent_id[0]) {
        return ai_tool_json_error("id (or agent_id) is required", 0);
    }
    coding_subagent_info_t info;
    memset(&info, 0, sizeof(info));
    char err_buf[256] = {0};
    if (coding_subagent_resume(agent_id, &info, err_buf, sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "resume_agent failed", 0);
    }
    const char* message = csilk_json_get_string(args, "message");
    if (message && message[0]) {
        bool wait = true;
        const csilk_json_t* w_n = csilk_json_get(args, "wait");
        if (w_n && csilk_json_is_bool(w_n)) {
            wait = csilk_json_bool_value(w_n);
        }
        int timeout_ms = (int)db_get_int(args, "timeout_ms");
        if (timeout_ms <= 0) {
            timeout_ms = 120000;
        }
        char* summary = NULL;
        bool  steered = false;
        if (coding_subagent_send_ex(agent_id,
                                    message,
                                    false,
                                    wait,
                                    timeout_ms,
                                    &info,
                                    wait ? &summary : NULL,
                                    &steered,
                                    ctx ? ctx->cancel_token : NULL,
                                    err_buf,
                                    sizeof(err_buf)) != 0) {
            free(summary);
            return ai_tool_json_error(err_buf[0] ? err_buf : "resume_agent follow-up failed", 0);
        }
        csilk_json_t* res = coding_tools_agent_priv_info_to_json(&info, summary ? summary : NULL);
        csilk_json_add_bool(res, "ok", (!wait) || (info.status == CODING_SUBAGENT_COMPLETED));
        csilk_json_add_bool(res, "resumed", true);
        free(summary);
        return ai_tool_json_serialize_free(res);
    }
    csilk_json_t* res = coding_tools_agent_priv_info_to_json(&info, NULL);
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "resumed", true);
    return ai_tool_json_serialize_free(res);
}
