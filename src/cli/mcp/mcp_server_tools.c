#include "cli/mcp/mcp_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/runtime/loop.h"
#include "csilk/csilk.h"
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

csilk_json_t*
mcp_build_tools_list_result(void)
{
    csilk_json_t* result = csilk_json_object();
    csilk_json_t* tools = csilk_json_array();

    /* Tool 1: codex */
    {
        csilk_json_t* t = csilk_json_object();
        csilk_json_add_string(t, "name", "codex");
        csilk_json_add_string(t,
                              "description",
                              "Run a pico-agent coding session in a local workspace and return its response and session_id.");
        csilk_json_t* schema = csilk_json_object();
        csilk_json_add_string(schema, "type", "object");
        csilk_json_t* props = csilk_json_object();

        csilk_json_t* p_prompt = csilk_json_object();
        csilk_json_add_string(p_prompt, "type", "string");
        csilk_json_add_string(p_prompt, "description", "Task prompt to execute");
        csilk_json_add_object(props, "prompt", p_prompt);

        csilk_json_t* p_cwd = csilk_json_object();
        csilk_json_add_string(p_cwd, "type", "string");
        csilk_json_add_string(p_cwd, "description", "Workspace directory path");
        csilk_json_add_object(props, "cwd", p_cwd);

        csilk_json_t* p_sb = csilk_json_object();
        csilk_json_add_string(p_sb, "type", "string");
        csilk_json_add_string(p_sb, "description", "Sandbox mode: read-only, workspace-write, or danger-full-access");
        csilk_json_add_object(props, "sandbox", p_sb);

        csilk_json_t* p_ap = csilk_json_object();
        csilk_json_add_string(p_ap, "type", "string");
        csilk_json_add_string(p_ap, "description", "Approval policy: untrusted, on-request, on-failure, or never");
        csilk_json_add_object(props, "approval-policy", p_ap);

        csilk_json_t* p_model = csilk_json_object();
        csilk_json_add_string(p_model, "type", "string");
        csilk_json_add_string(p_model, "description", "Optional model override");
        csilk_json_add_object(props, "model", p_model);

        csilk_json_t* p_prov = csilk_json_object();
        csilk_json_add_string(p_prov, "type", "string");
        csilk_json_add_string(p_prov, "description", "Optional provider override");
        csilk_json_add_object(props, "provider", p_prov);

        csilk_json_t* p_prof = csilk_json_object();
        csilk_json_add_string(p_prof, "type", "string");
        csilk_json_add_string(p_prof, "description", "Optional config profile name");
        csilk_json_add_object(props, "profile", p_prof);

        csilk_json_t* p_eff = csilk_json_object();
        csilk_json_add_string(p_eff, "type", "string");
        csilk_json_add_string(p_eff, "description", "Reasoning effort: auto, low, medium, or high");
        csilk_json_add_object(props, "reasoning_effort", p_eff);

        csilk_json_t* p_ws = csilk_json_object();
        csilk_json_add_string(p_ws, "type", "boolean");
        csilk_json_add_string(p_ws, "description", "Enable web_search tools");
        csilk_json_add_object(props, "web_search", p_ws);

        csilk_json_t* p_bi = csilk_json_object();
        csilk_json_add_string(p_bi, "type", "string");
        csilk_json_add_string(p_bi, "description", "Optional base instructions override");
        csilk_json_add_object(props, "base-instructions", p_bi);

        csilk_json_t* p_di = csilk_json_object();
        csilk_json_add_string(p_di, "type", "string");
        csilk_json_add_string(p_di, "description", "Optional developer instructions override");
        csilk_json_add_object(props, "developer-instructions", p_di);

        csilk_json_t* p_cp = csilk_json_object();
        csilk_json_add_string(p_cp, "type", "string");
        csilk_json_add_string(p_cp, "description", "Optional compaction prompt hint");
        csilk_json_add_object(props, "compact-prompt", p_cp);

        csilk_json_add_object(schema, "properties", props);
        csilk_json_t* req = csilk_json_array();
        csilk_json_array_append(req, csilk_json_string_new("prompt"));
        csilk_json_add_array(schema, "required", req);
        csilk_json_add_object(t, "inputSchema", schema);
        csilk_json_array_append(tools, t);
    }

    /* Tool 2: codex-reply */
    {
        csilk_json_t* t = csilk_json_object();
        csilk_json_add_string(t, "name", "codex-reply");
        csilk_json_add_string(t,
                              "description",
                              "Continue an existing pico-agent coding session by session_id or conversationId.");
        csilk_json_t* schema = csilk_json_object();
        csilk_json_add_string(schema, "type", "object");
        csilk_json_t* props = csilk_json_object();

        csilk_json_t* p_sid = csilk_json_object();
        csilk_json_add_string(p_sid, "type", "string");
        csilk_json_add_string(p_sid, "description", "Existing session ID returned by codex");
        csilk_json_add_object(props, "session_id", p_sid);

        csilk_json_t* p_cid = csilk_json_object();
        csilk_json_add_string(p_cid, "type", "string");
        csilk_json_add_string(p_cid, "description", "Alias for session_id (Codex conversationId)");
        csilk_json_add_object(props, "conversationId", p_cid);

        csilk_json_t* p_tid = csilk_json_object();
        csilk_json_add_string(p_tid, "type", "string");
        csilk_json_add_string(p_tid, "description", "Alias for session_id (Codex threadId)");
        csilk_json_add_object(props, "threadId", p_tid);

        csilk_json_t* p_prompt = csilk_json_object();
        csilk_json_add_string(p_prompt, "type", "string");
        csilk_json_add_string(p_prompt, "description", "Follow-up prompt");
        csilk_json_add_object(props, "prompt", p_prompt);

        csilk_json_add_object(schema, "properties", props);
        csilk_json_t* req = csilk_json_array();
        csilk_json_array_append(req, csilk_json_string_new("prompt"));
        csilk_json_add_array(schema, "required", req);
        csilk_json_add_object(t, "inputSchema", schema);
        csilk_json_array_append(tools, t);
    }

    csilk_json_add_array(result, "tools", tools);
    return result;
}

void
mcp_handle_tools_call(const mcp_srv_opts_t* opts,
                  const csilk_json_t*   id_node,
                  const csilk_json_t*   params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const csilk_json_t* args = params ? csilk_json_get_object(params, "arguments") : NULL;
    if (!name || !name[0]) {
        mcp_send_error(id_node, -32602, "missing tool name");
        return;
    }

    bool is_start = (strcmp(name, "codex") == 0 || strcmp(name, "pico_agent") == 0);
    bool is_reply = (strcmp(name, "codex-reply") == 0 || strcmp(name, "pico_agent_reply") == 0);
    if (!is_start && !is_reply) {
        mcp_send_error(id_node, -32602, "unknown tool name");
        return;
    }

    const char* prompt = args ? csilk_json_get_string(args, "prompt") : NULL;
    if (!prompt || !prompt[0]) {
        mcp_send_error(id_node, -32602, "arguments.prompt is required");
        return;
    }

    char                    session_id[64] = {0};
    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    csilk_json_t* history = NULL;
    char          ws_real[PATH_MAX] = {0};

    if (is_reply) {
        const char* sid = args ? csilk_json_get_string(args, "session_id") : NULL;
        if (!sid || !sid[0]) {
            sid = args ? csilk_json_get_string(args, "conversationId") : NULL;
        }
        if (!sid || !sid[0]) {
            sid = args ? csilk_json_get_string(args, "threadId") : NULL;
        }
        if (!sid || !sid[0]) {
            mcp_send_error(id_node, -32602, "arguments.session_id, conversationId, or threadId is required");
            return;
        }
        if (pico_cli_session_load(sid, &meta, &history) != 0 || !history) {
            csilk_json_t* res = csilk_json_object();
            csilk_json_t* content = csilk_json_array();
            csilk_json_t* item = csilk_json_object();
            csilk_json_add_string(item, "type", "text");
            csilk_json_add_string(item, "text", "session not found");
            csilk_json_array_append(content, item);
            csilk_json_add_array(res, "content", content);
            csilk_json_add_bool(res, "isError", true);
            mcp_send_result(id_node, res);
            return;
        }
        snprintf(session_id, sizeof(session_id), "%s", meta.id);
        char        def_real[PATH_MAX];
        const char* use_cwd = meta.workspace_root[0] ? meta.workspace_root : opts->default_cwd;
        if (!realpath(opts->default_cwd, def_real) || !realpath(use_cwd, ws_real) ||
            !coding_path_is_within(def_real, ws_real)) {
            csilk_json_free(history);
            mcp_send_error(id_node, -32602, "session workspace outside allowed cwd");
            return;
        }
    } else {
        pico_cli_session_generate_id(session_id, sizeof(session_id));
        history = csilk_json_array();
        const char* req_cwd = args ? csilk_json_get_string(args, "cwd") : NULL;
        const char* use_cwd = (req_cwd && req_cwd[0]) ? req_cwd : opts->default_cwd;
        char        def_real[PATH_MAX];
        if (!realpath(use_cwd, ws_real) ||
            (req_cwd && req_cwd[0] &&
             (!realpath(opts->default_cwd, def_real) ||
              !coding_path_is_within(def_real, ws_real)))) {
            csilk_json_free(history);
            mcp_send_error(id_node, -32602, "workspace directory missing or outside allowed cwd");
            return;
        }
        snprintf(meta.id, sizeof(meta.id), "%s", session_id);
        snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", ws_real);
        meta.sandbox = opts->has_sandbox ? opts->sandbox : AI_SANDBOX_WORKSPACE_WRITE;
        meta.approval = opts->has_approval ? opts->approval : AI_APPROVAL_ON_REQUEST;
    }

    const char* req_prof = args ? csilk_json_get_string(args, "profile") : NULL;
    pico_coding_config_t cfg;
    pico_coding_config_load(ws_real, (req_prof && req_prof[0]) ? req_prof : opts->profile, &cfg);
    coding_exec_policy_set_rules(cfg.exec_rules, cfg.exec_rule_count);
    coding_shell_env_policy_set(&cfg.env_policy);
    coding_hooks_set_with_plugins(&cfg.hooks);
    if (cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(cfg.hooks_enabled);
    }
    if (cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(cfg.mcp_pool);
    }
    pico_coding_config_apply_lsp_runtime(&cfg);
    const char* dev_ovr = args ? csilk_json_get_string(args, "developer-instructions") : NULL;
    if (!dev_ovr || !dev_ovr[0]) {
        dev_ovr = args ? csilk_json_get_string(args, "developer_instructions") : NULL;
    }
    const char* base_ovr = args ? csilk_json_get_string(args, "base-instructions") : NULL;
    coding_context_set_overrides(
        cfg.personality,
        (dev_ovr && dev_ovr[0]) ? dev_ovr : cfg.developer_instructions,
        cfg.model_instructions_file);
    (void)(args ? csilk_json_get_string(args, "compact-prompt") : NULL);
    coding_sandbox_set_default_network_access(cfg.has_sandbox_network
                                                  ? cfg.sandbox_network_access
                                                  : false);
    coding_context_set_doc_config((size_t)(cfg.project_doc_max_bytes > 0
                                               ? cfg.project_doc_max_bytes
                                               : 0),
                                  cfg.project_doc_fallback_filenames,
                                  cfg.project_doc_fallback_count);
    coding_context_set_verbosity(cfg.model_verbosity);

    ai_sandbox_mode_t eff_sb = meta.sandbox;
    if (!is_reply && cfg.has_sandbox && !opts->has_sandbox) {
        eff_sb = cfg.sandbox;
    }
    if (opts->has_sandbox && opts->sandbox < eff_sb) {
        eff_sb = opts->sandbox;
    }
    const char* req_sb = args ? csilk_json_get_string(args, "sandbox") : NULL;
    if (req_sb && req_sb[0]) {
        ai_sandbox_mode_t asked_sb = ai_sandbox_mode_from_string(req_sb);
        /* Only allow tightening sandbox per-call beyond startup/session ceiling */
        if (asked_sb < eff_sb) {
            eff_sb = asked_sb;
        }
    }

    ai_approval_policy_t eff_ap = meta.approval;
    if (!is_reply && cfg.has_approval && !opts->has_approval) {
        eff_ap = cfg.approval;
    }
    if (opts->has_approval && opts->approval < eff_ap) {
        eff_ap = opts->approval;
    }
    const char* req_ap = args ? csilk_json_get_string(args, "approval-policy") : NULL;
    if (!req_ap || !req_ap[0]) {
        req_ap = args ? csilk_json_get_string(args, "approval_policy") : NULL;
    }
    if (req_ap && req_ap[0]) {
        ai_approval_policy_t asked_ap = ai_approval_policy_from_string(req_ap);
        /* Only allow tightening approval policy per-call */
        if (asked_ap < eff_ap) {
            eff_ap = asked_ap;
        }
    }

    const char* req_prov = args ? csilk_json_get_string(args, "provider") : NULL;
    const char* eff_prov = (req_prov && req_prov[0])
                               ? req_prov
                               : (is_reply && meta.provider[0]
                                      ? meta.provider
                                      : (opts->provider[0] ? opts->provider : cfg.provider));

    const char* req_model = args ? csilk_json_get_string(args, "model") : NULL;
    const char* eff_model = (req_model && req_model[0])
                                ? req_model
                                : (is_reply && meta.model[0]
                                       ? meta.model
                                       : (opts->model[0] ? opts->model : cfg.model));

    const char* req_eff = args ? csilk_json_get_string(args, "reasoning_effort") : NULL;
    const char* eff_effort = (req_eff && req_eff[0])
                                 ? req_eff
                                 : (is_reply && meta.reasoning_effort[0]
                                        ? meta.reasoning_effort
                                        : cfg.reasoning_effort);

    bool eff_ws = cfg.has_web_search ? cfg.web_search : false;
    if (args) {
        const csilk_json_t* wn = csilk_json_get(args, "web_search");
        if (wn && csilk_json_is_bool(wn)) {
            eff_ws = csilk_json_bool_value(wn);
        }
    }
    {
        pico_config_requirements_t reqs;
        if (pico_coding_requirements_load(&reqs, false, NULL, 0) == 0 && reqs.loaded) {
            bool cl = false;
            eff_sb = pico_coding_requirements_clamp_sandbox(&reqs, eff_sb, &cl);
            eff_ap = pico_coding_requirements_clamp_approval(&reqs, eff_ap, &cl);
            if (!pico_coding_requirements_allows_web_search(&reqs, eff_ws ? "live" : "disabled")) {
                eff_ws = false;
            }
            if (reqs.has_allow_sandbox_network && !reqs.allow_sandbox_network) {
                coding_sandbox_set_default_network_access(false);
            }
        }
    }

    char* expanded_at = pico_cli_expand_at_mentions(ws_real, prompt, NULL, 0);
    char* expanded_prompt = coding_skills_expand_dollar_mentions(
        ws_real, expanded_at ? expanded_at : prompt, NULL, 0);
    free(expanded_at);

    csilk_json_t* umsg = csilk_json_object();
    csilk_json_add_string(umsg, "role", "user");
    if (base_ovr && base_ovr[0]) {
        const char* body = expanded_prompt ? expanded_prompt : prompt;
        size_t      blen = strlen(base_ovr) + strlen(body) + 8;
        char*       comb = (char*)malloc(blen);
        if (comb) {
            snprintf(comb, blen, "%s\n\n%s", base_ovr, body);
            csilk_json_add_string(umsg, "content", comb);
            free(comb);
        } else {
            csilk_json_add_string(umsg, "content", body);
        }
    } else {
        csilk_json_add_string(umsg, "content", expanded_prompt ? expanded_prompt : prompt);
    }
    csilk_json_array_append(history, umsg);
    free(expanded_prompt);

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.enable_coding_tools = true;
    rctx.enable_web_search = eff_ws;
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", ws_real);
    rctx.sandbox_mode = eff_sb;
    rctx.approval_policy = eff_ap;
    rctx.disable_stream = true;
    rctx.cancel_token = &mcp_s_call_cancel;
    rctx.limits.max_iterations = cfg.max_turns > 0 ? cfg.max_turns : AI_CODING_DEFAULT_MAX_TURNS;
    rctx.limits.tool_budget = rctx.limits.max_iterations * 6 > 120 ? rctx.limits.max_iterations * 6 : 120;
    if (eff_prov && eff_prov[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", eff_prov);
    }
    if (eff_model && eff_model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", eff_model);
    }
    if (eff_effort && eff_effort[0] && strcmp(eff_effort, "auto") != 0) {
        snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "%s", eff_effort);
    }
    for (size_t i = 0;
         i < cfg.extra_writable_dir_count && i < AI_MAX_EXTRA_WRITABLE_DIRS;
         i++) {
        snprintf(rctx.extra_writable_dirs[rctx.extra_writable_dir_count++],
                 sizeof(rctx.extra_writable_dirs[0]),
                 "%s",
                 cfg.extra_writable_dirs[i]);
    }
    csilk_json_free(rctx.messages);
    rctx.messages = csilk_json_copy(history);

    const csilk_json_t* meta_obj = params ? csilk_json_get_object(params, "_meta") : NULL;
    const csilk_json_t* prog_tok = meta_obj ? csilk_json_get(meta_obj, "progressToken") : NULL;
    mcp_prog_ctx_t      pctx;
    memset(&pctx, 0, sizeof(pctx));
    snprintf(pctx.session_id, sizeof(pctx.session_id), "%s", session_id);
    pctx.progress_token = prog_tok;

    ai_runtime_callbacks_t cbs = {
        .on_tool_call = mcp_on_tool_call,
        .on_tool_result = mcp_on_tool_result,
    };
    ai_runtime_result_t rres = ai_runtime_execute_with_callbacks(NULL, &rctx, &cbs, &pctx, NULL);
    bool                ok = (rres.status.code == AI_RUNTIME_ERR_OK);
    mcp_emit_event(&pctx, "turn_complete", ok ? "completed" : "failed");
    const char*         reply = ok ? (rres.final_content ? rres.final_content : "")
                                   : (rres.status.detail[0] ? rres.status.detail
                                                            : (rres.status.message[0]
                                                                   ? rres.status.message
                                                                   : "agent execution failed"));

    if (ok && rres.final_content && rres.final_content[0]) {
        csilk_json_t* amsg = csilk_json_object();
        csilk_json_add_string(amsg, "role", "assistant");
        csilk_json_add_string(amsg, "content", rres.final_content);
        csilk_json_array_append(history, amsg);
    }

    snprintf(meta.id, sizeof(meta.id), "%s", session_id);
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", ws_real);
    snprintf(meta.provider, sizeof(meta.provider), "%s", eff_prov ? eff_prov : "");
    snprintf(meta.model, sizeof(meta.model), "%s", eff_model ? eff_model : "");
    snprintf(meta.reasoning_effort, sizeof(meta.reasoning_effort), "%s", eff_effort ? eff_effort : "");
    meta.sandbox = eff_sb;
    meta.approval = eff_ap;
    meta.message_count = (int)csilk_json_array_size(history);
    meta.total_tokens += rres.stats.total_tokens;
    meta.total_cost += rres.stats.total_cost;
    if (!meta.title[0]) {
        snprintf(meta.title, sizeof(meta.title), "%.80s", prompt);
    }
    (void)pico_cli_session_save(&meta, history);
    coding_hooks_run_stop(ws_real, session_id, ok ? "ok" : "error", rres.stats.total_tokens, reply);

    csilk_json_t* res = csilk_json_object();
    csilk_json_t* content = csilk_json_array();
    csilk_json_t* item = csilk_json_object();
    csilk_json_add_string(item, "type", "text");
    csilk_json_add_string(item, "text", reply);
    csilk_json_array_append(content, item);
    csilk_json_add_array(res, "content", content);

    csilk_json_t* structured = csilk_json_object();
    csilk_json_add_string(structured, "session_id", session_id);
    csilk_json_add_string(structured, "conversationId", session_id);
    csilk_json_add_string(structured, "threadId", session_id);
    csilk_json_add_string(structured, "finish_reason", rres.stats.finish_reason);
    csilk_json_add_int(structured, "total_tokens", rres.stats.total_tokens);
    csilk_json_add_number(structured, "cost_usd", rres.stats.total_cost);
    csilk_json_add_object(res, "structuredContent", structured);
    csilk_json_add_bool(res, "isError", !ok);

    mcp_send_result(id_node, res);

    free(rres.final_content);
    ai_runtime_context_free(&rctx);
    csilk_json_free(history);
}

void*
mcp_tools_call_worker(void* arg)
{
    mcp_call_job_t* job = (mcp_call_job_t*)arg;
    mcp_handle_tools_call(&job->opts, job->id_node, job->params);
    csilk_json_free(job->id_node);
    csilk_json_free(job->params);
    free(job);
    pthread_mutex_lock(&mcp_s_call_lock);
    mcp_s_call_running = false;
    mcp_s_active_id[0] = '\0';
    pthread_mutex_unlock(&mcp_s_call_lock);
    return NULL;
}

void
mcp_handle_resources_templates_list(const csilk_json_t* id_node)
{
    csilk_json_t* res = csilk_json_object();
    csilk_json_t* arr = csilk_json_array();
    csilk_json_t* t1 = csilk_json_object();
    csilk_json_add_string(t1, "uriTemplate", "workspace://git/{kind}");
    csilk_json_add_string(t1, "name", "git-state");
    csilk_json_add_string(t1, "description", "Workspace git status or diff");
    csilk_json_add_string(t1, "mimeType", "text/plain");
    csilk_json_array_append(arr, t1);
    csilk_json_add_array(res, "resourceTemplates", arr);
    mcp_send_result(id_node, res);
}

