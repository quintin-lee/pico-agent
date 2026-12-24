#include "cli/mcp/mcp_server.h"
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

static pthread_mutex_t s_mcp_stdout_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_mcp_call_lock = PTHREAD_MUTEX_INITIALIZER;
static bool            s_mcp_call_running = false;
static volatile bool   s_mcp_call_cancel = false;
static char            s_mcp_active_id[128] = {0};
static pthread_t       s_mcp_call_thread;
static bool            s_mcp_call_thread_valid = false;

static void
id_node_key(const csilk_json_t* id_node, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!id_node || csilk_json_is_null(id_node)) {
        return;
    }
    if (csilk_json_is_string(id_node)) {
        const char* s = csilk_json_string_value(id_node);
        snprintf(out, cap, "s:%s", s ? s : "");
    } else if (csilk_json_is_number(id_node)) {
        snprintf(out, cap, "n:%lld", (long long)csilk_json_as_int64(id_node, 0));
    }
}

typedef struct {
    char                 default_cwd[PATH_MAX];
    char                 config_path[PATH_MAX];
    char                 provider[64];
    char                 model[128];
    char                 profile[64];
    ai_sandbox_mode_t    sandbox;
    bool                 has_sandbox;
    ai_approval_policy_t approval;
    bool                 has_approval;
} mcp_srv_opts_t;

static void
send_json_line(const csilk_json_t* obj)
{
    size_t len = 0;
    char*  raw = csilk_json_serialize(obj, &len);
    if (!raw) {
        return;
    }
    pthread_mutex_lock(&s_mcp_stdout_lock);
    fwrite(raw, 1, len, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    pthread_mutex_unlock(&s_mcp_stdout_lock);
    free(raw);
}

static void send_result(const csilk_json_t* id_node, csilk_json_t* result);
static void send_error(const csilk_json_t* id_node, int code, const char* msg);

static void
send_notification(const char* method, csilk_json_t* params)
{
    csilk_json_t* n = csilk_json_object();
    csilk_json_add_string(n, "jsonrpc", "2.0");
    csilk_json_add_string(n, "method", method ? method : "");
    csilk_json_add_object(n, "params", params ? params : csilk_json_object());
    send_json_line(n);
    csilk_json_free(n);
}

typedef struct {
    char                session_id[64];
    const csilk_json_t* progress_token;
    int                 step;
} mcp_prog_ctx_t;

static void
mcp_emit_event(mcp_prog_ctx_t* pc, const char* kind, const char* detail)
{
    if (!pc) {
        return;
    }
    pc->step++;
    csilk_json_t* np = csilk_json_object();
    csilk_json_add_string(np, "level", "info");
    csilk_json_add_string(np, "logger", "pico-agent");
    csilk_json_t* data = csilk_json_object();
    csilk_json_add_string(data, "session_id", pc->session_id);
    csilk_json_add_string(data, "event", kind ? kind : "event");
    csilk_json_add_string(data, "detail", detail ? detail : "");
    csilk_json_add_object(np, "data", data);
    send_notification("notifications/message", np);

    if (pc->progress_token) {
        csilk_json_t* pp = csilk_json_object();
        csilk_json_add_object(pp, "progressToken", csilk_json_copy(pc->progress_token));
        csilk_json_add_int(pp, "progress", pc->step);
        csilk_json_add_string(pp, "message", detail ? detail : "");
        send_notification("notifications/progress", pp);
    }
}

static void
mcp_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    (void)id;
    char summary[256] = {0};
    pico_cli_format_tool_call(name ? name : "tool", args_json ? args_json : "{}", summary, sizeof(summary));
    mcp_emit_event((mcp_prog_ctx_t*)udata, "tool_call", summary[0] ? summary : (name ? name : "tool"));
}

static void
mcp_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    (void)id;
    (void)result_json;
    mcp_emit_event((mcp_prog_ctx_t*)udata, "tool_result", name ? name : "tool");
}

static void
handle_prompts_list(const mcp_srv_opts_t* opts, const csilk_json_t* id_node)
{
    char ws_real[PATH_MAX];
    if (!realpath(opts->default_cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", opts->default_cwd);
    }
    coding_prompt_meta_t items[64];
    size_t               n = coding_prompts_discover(ws_real, items, 64);
    csilk_json_t*        res = csilk_json_object();
    csilk_json_t*        arr = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", items[i].name);
        csilk_json_add_string(o, "description", items[i].description);
        if (items[i].argument_hint[0]) {
            csilk_json_t* args = csilk_json_array();
            csilk_json_t* a = csilk_json_object();
            csilk_json_add_string(a, "name", "arguments");
            csilk_json_add_string(a, "description", items[i].argument_hint);
            csilk_json_add_bool(a, "required", false);
            csilk_json_array_append(args, a);
            csilk_json_add_array(o, "arguments", args);
        }
        csilk_json_array_append(arr, o);
    }
    csilk_json_add_array(res, "prompts", arr);
    send_result(id_node, res);
}

static void
handle_prompts_get(const mcp_srv_opts_t* opts,
                   const csilk_json_t*   id_node,
                   const csilk_json_t*   params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        send_error(id_node, -32602, "params.name is required");
        return;
    }
    char ws_real[PATH_MAX];
    if (!realpath(opts->default_cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", opts->default_cwd);
    }
    char line_buf[2048];
    int  pos = snprintf(line_buf, sizeof(line_buf), "/prompts:%s", name);
    const csilk_json_t* args_obj = params ? csilk_json_get_object(params, "arguments") : NULL;
    if (args_obj && csilk_json_is_object(args_obj) && pos > 0 && pos < (int)sizeof(line_buf)) {
        size_t n = csilk_json_object_size(args_obj);
        for (size_t i = 0; i < n && pos + 4 < (int)sizeof(line_buf); i++) {
            const char*         k = csilk_json_object_key(args_obj, i);
            const csilk_json_t* v = csilk_json_object_val(args_obj, i);
            const char*         vs = v ? csilk_json_string_value(v) : NULL;
            if (!k || !vs) {
                continue;
            }
            if (strcmp(k, "arguments") == 0) {
                pos += snprintf(line_buf + pos, sizeof(line_buf) - (size_t)pos, " %s", vs);
            } else {
                pos += snprintf(line_buf + pos, sizeof(line_buf) - (size_t)pos, " %s=%s", k, vs);
            }
        }
    }
    char  out_name[128] = {0};
    char  err_buf[256] = {0};
    char* expanded = coding_prompts_expand(ws_real, line_buf, out_name, sizeof(out_name), err_buf, sizeof(err_buf));
    if (!expanded) {
        send_error(id_node, -32602, err_buf[0] ? err_buf : "prompt not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "description", out_name[0] ? out_name : name);
    csilk_json_t* msgs = csilk_json_array();
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "role", "user");
    csilk_json_t* c = csilk_json_object();
    csilk_json_add_string(c, "type", "text");
    csilk_json_add_string(c, "text", expanded);
    csilk_json_add_object(m, "content", c);
    csilk_json_array_append(msgs, m);
    csilk_json_add_array(res, "messages", msgs);
    free(expanded);
    send_result(id_node, res);
}

static void
handle_resources_list(const csilk_json_t* id_node)
{
    csilk_json_t* res = csilk_json_object();
    csilk_json_t* arr = csilk_json_array();
    static const char* const k_uris[3][3] = {
        {"workspace://git/status", "Git Status", "text/plain"},
        {"workspace://git/diff", "Git Diff", "text/x-diff"},
        {"workspace://config", "Workspace Config", "application/json"},
    };
    for (int i = 0; i < 3; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "uri", k_uris[i][0]);
        csilk_json_add_string(o, "name", k_uris[i][1]);
        csilk_json_add_string(o, "mimeType", k_uris[i][2]);
        csilk_json_array_append(arr, o);
    }
    csilk_json_add_array(res, "resources", arr);
    send_result(id_node, res);
}

static void
handle_resources_read(const mcp_srv_opts_t* opts,
                      const csilk_json_t*   id_node,
                      const csilk_json_t*   params)
{
    const char* uri = params ? csilk_json_get_string(params, "uri") : NULL;
    if (!uri || !uri[0]) {
        send_error(id_node, -32602, "params.uri is required");
        return;
    }
    char ws_real[PATH_MAX];
    if (!realpath(opts->default_cwd, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", opts->default_cwd);
    }
    const char* mime = "text/plain";
    char*       text = NULL;
    if (strcmp(uri, "workspace://git/status") == 0) {
        char* branch = NULL;
        char* status = NULL;
        coding_get_git_diff(ws_real, &branch, &status, NULL);
        size_t cap = (branch ? strlen(branch) : 0) + (status ? strlen(status) : 0) + 64;
        text = (char*)malloc(cap);
        if (text) {
            snprintf(text, cap, "branch: %s\n%s",
                     (branch && branch[0]) ? branch : "(none)",
                     (status && status[0]) ? status : "(clean)");
        }
        free(branch);
        free(status);
    } else if (strcmp(uri, "workspace://git/diff") == 0) {
        mime = "text/x-diff";
        char* diff = NULL;
        coding_get_git_diff(ws_real, NULL, NULL, &diff);
        text = (diff && diff[0]) ? diff : (free(diff), strdup("(clean)"));
    } else if (strcmp(uri, "workspace://config") == 0) {
        mime = "application/json";
        pico_coding_config_t cfg;
        pico_coding_config_load(ws_real, opts->profile, &cfg);
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "workspace", ws_real);
        csilk_json_add_string(o, "sandbox", ai_sandbox_mode_to_string(cfg.has_sandbox ? cfg.sandbox : opts->sandbox));
        csilk_json_add_string(o, "approval", ai_approval_policy_to_string(cfg.has_approval ? cfg.approval : opts->approval));
        csilk_json_add_string(o, "provider", cfg.provider);
        csilk_json_add_string(o, "model", cfg.model);
        csilk_json_add_string(o, "trust_level", cfg.workspace_trust_level[0] ? cfg.workspace_trust_level : "unset");
        csilk_json_add_bool(o, "sandbox_network_access", cfg.has_sandbox_network ? cfg.sandbox_network_access : false);
        csilk_json_add_string(o, "model_verbosity", cfg.model_verbosity[0] ? cfg.model_verbosity : "default");
        text = csilk_json_serialize_pretty(o, NULL);
        csilk_json_free(o);
    } else {
        send_error(id_node, -32602, "unknown resource URI");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_t* contents = csilk_json_array();
    csilk_json_t* item = csilk_json_object();
    csilk_json_add_string(item, "uri", uri);
    csilk_json_add_string(item, "mimeType", mime);
    csilk_json_add_string(item, "text", text ? text : "");
    csilk_json_array_append(contents, item);
    csilk_json_add_array(res, "contents", contents);
    free(text);
    send_result(id_node, res);
}

static void
send_result(const csilk_json_t* id_node, csilk_json_t* result)
{
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "jsonrpc", "2.0");
    if (id_node) {
        csilk_json_add_object(resp, "id", csilk_json_copy(id_node));
    } else {
        csilk_json_add_null(resp, "id");
    }
    csilk_json_add_object(resp, "result", result ? result : csilk_json_object());
    send_json_line(resp);
    csilk_json_free(resp);
}

static void
send_error(const csilk_json_t* id_node, int code, const char* msg)
{
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "jsonrpc", "2.0");
    if (id_node) {
        csilk_json_add_object(resp, "id", csilk_json_copy(id_node));
    } else {
        csilk_json_add_null(resp, "id");
    }
    csilk_json_t* err = csilk_json_object();
    csilk_json_add_int(err, "code", code);
    csilk_json_add_string(err, "message", msg ? msg : "error");
    csilk_json_add_object(resp, "error", err);
    send_json_line(resp);
    csilk_json_free(resp);
}

static csilk_json_t*
build_tools_list_result(void)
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

static void
handle_tools_call(const mcp_srv_opts_t* opts,
                  const csilk_json_t*   id_node,
                  const csilk_json_t*   params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const csilk_json_t* args = params ? csilk_json_get_object(params, "arguments") : NULL;
    if (!name || !name[0]) {
        send_error(id_node, -32602, "missing tool name");
        return;
    }

    bool is_start = (strcmp(name, "codex") == 0 || strcmp(name, "pico_agent") == 0);
    bool is_reply = (strcmp(name, "codex-reply") == 0 || strcmp(name, "pico_agent_reply") == 0);
    if (!is_start && !is_reply) {
        send_error(id_node, -32602, "unknown tool name");
        return;
    }

    const char* prompt = args ? csilk_json_get_string(args, "prompt") : NULL;
    if (!prompt || !prompt[0]) {
        send_error(id_node, -32602, "arguments.prompt is required");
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
            send_error(id_node, -32602, "arguments.session_id, conversationId, or threadId is required");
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
            send_result(id_node, res);
            return;
        }
        snprintf(session_id, sizeof(session_id), "%s", meta.id);
        if (meta.workspace_root[0]) {
            if (!realpath(meta.workspace_root, ws_real)) {
                snprintf(ws_real, sizeof(ws_real), "%s", meta.workspace_root);
            }
        } else if (!realpath(opts->default_cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", opts->default_cwd);
        }
    } else {
        pico_cli_session_generate_id(session_id, sizeof(session_id));
        history = csilk_json_array();
        const char* req_cwd = args ? csilk_json_get_string(args, "cwd") : NULL;
        const char* use_cwd = (req_cwd && req_cwd[0]) ? req_cwd : opts->default_cwd;
        if (!realpath(use_cwd, ws_real)) {
            csilk_json_free(history);
            send_error(id_node, -32602, "workspace directory does not exist");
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
    coding_hooks_set(&cfg.hooks);
    if (cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(cfg.hooks_enabled);
    }
    if (cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(cfg.mcp_pool);
    }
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
    const char* req_sb = args ? csilk_json_get_string(args, "sandbox") : NULL;
    if (req_sb && req_sb[0]) {
        eff_sb = ai_sandbox_mode_from_string(req_sb);
    }

    ai_approval_policy_t eff_ap = meta.approval;
    if (!is_reply && cfg.has_approval && !opts->has_approval) {
        eff_ap = cfg.approval;
    }
    const char* req_ap = args ? csilk_json_get_string(args, "approval-policy") : NULL;
    if (!req_ap || !req_ap[0]) {
        req_ap = args ? csilk_json_get_string(args, "approval_policy") : NULL;
    }
    if (req_ap && req_ap[0]) {
        eff_ap = ai_approval_policy_from_string(req_ap);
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
    rctx.cancel_token = &s_mcp_call_cancel;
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

    send_result(id_node, res);

    free(rres.final_content);
    ai_runtime_context_free(&rctx);
    csilk_json_free(history);
}

typedef struct {
    mcp_srv_opts_t opts;
    csilk_json_t*  id_node;
    csilk_json_t*  params;
} mcp_call_job_t;

static void*
mcp_tools_call_worker(void* arg)
{
    mcp_call_job_t* job = (mcp_call_job_t*)arg;
    handle_tools_call(&job->opts, job->id_node, job->params);
    csilk_json_free(job->id_node);
    csilk_json_free(job->params);
    free(job);
    pthread_mutex_lock(&s_mcp_call_lock);
    s_mcp_call_running = false;
    s_mcp_active_id[0] = '\0';
    pthread_mutex_unlock(&s_mcp_call_lock);
    return NULL;
}

static void
handle_resources_templates_list(const csilk_json_t* id_node)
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
    send_result(id_node, res);
}

int
pico_mcp_server_run(int argc, char** argv)
{
    mcp_srv_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    snprintf(opts.default_cwd, sizeof(opts.default_cwd), ".");
    opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    opts.approval = AI_APPROVAL_ON_REQUEST;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            fprintf(stderr,
                    "Usage: pico-agent mcp-server [options]\n"
                    "Options:\n"
                    "  -C, --cwd <dir>        Default workspace directory\n"
                    "  --config <path>        AI provider config JSON\n"
                    "  -s, --sandbox <mode>   read-only | workspace-write | danger-full-access\n"
                    "  -a, --approval <pol>   untrusted | on-request | on-failure | never\n"
                    "  -m, --model <name>     Default model override\n"
                    "  --provider <id>        Default provider override\n"
                    "  -p, --profile <name>   Default config profile\n");
            return 0;
        } else if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0) &&
                   i + 1 < argc) {
            snprintf(opts.default_cwd, sizeof(opts.default_cwd), "%s", argv[++i]);
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            snprintf(opts.config_path, sizeof(opts.config_path), "%s", argv[++i]);
        } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--sandbox") == 0) && i + 1 < argc) {
            opts.sandbox = ai_sandbox_mode_from_string(argv[++i]);
            opts.has_sandbox = true;
        } else if ((strcmp(a, "-a") == 0 || strcmp(a, "--approval") == 0) && i + 1 < argc) {
            opts.approval = ai_approval_policy_from_string(argv[++i]);
            opts.has_approval = true;
        } else if ((strcmp(a, "-m") == 0 || strcmp(a, "--model") == 0) && i + 1 < argc) {
            snprintf(opts.model, sizeof(opts.model), "%s", argv[++i]);
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            snprintf(opts.provider, sizeof(opts.provider), "%s", argv[++i]);
        } else if ((strcmp(a, "-p") == 0 || strcmp(a, "--profile") == 0) && i + 1 < argc) {
            snprintf(opts.profile, sizeof(opts.profile), "%s", argv[++i]);
        } else {
            fprintf(stderr, "mcp-server: unknown option: %s\n", a);
            return 1;
        }
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts.config_path[0] ? opts.config_path : NULL,
                                err_buf,
                                sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        return 1;
    }

    char*   line = NULL;
    size_t  cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        csilk_json_t* msg = csilk_json_parse(line);
        if (!msg || !csilk_json_is_object(msg)) {
            csilk_json_free(msg);
            send_error(NULL, -32700, "parse error");
            continue;
        }
        const csilk_json_t* id_node = csilk_json_get(msg, "id");
        const char*         method = csilk_json_get_string(msg, "method");
        const csilk_json_t* params = csilk_json_get_object(msg, "params");

        if (!method || !method[0]) {
            csilk_json_free(msg);
            continue;
        }
        /* Notifications have no id and expect no response */
        if (!id_node || strcmp(method, "notifications/initialized") == 0 ||
            strncmp(method, "notifications/", 14) == 0) {
            if (strcmp(method, "notifications/cancelled") == 0 && params) {
                char req_key[128] = {0};
                id_node_key(csilk_json_get(params, "requestId"), req_key, sizeof(req_key));
                pthread_mutex_lock(&s_mcp_call_lock);
                if (s_mcp_call_running &&
                    (!req_key[0] || strcmp(req_key, s_mcp_active_id) == 0)) {
                    s_mcp_call_cancel = true;
                }
                pthread_mutex_unlock(&s_mcp_call_lock);
            }
            csilk_json_free(msg);
            continue;
        }

        if (strcmp(method, "initialize") == 0) {
            csilk_json_t* res = csilk_json_object();
            csilk_json_add_string(res, "protocolVersion", "2024-11-05");
            csilk_json_t* caps = csilk_json_object();
            csilk_json_add_object(caps, "tools", csilk_json_object());
            csilk_json_add_object(caps, "logging", csilk_json_object());
            csilk_json_add_object(caps, "prompts", csilk_json_object());
            csilk_json_add_object(caps, "resources", csilk_json_object());
            csilk_json_add_object(res, "capabilities", caps);
            csilk_json_t* info = csilk_json_object();
            csilk_json_add_string(info, "name", "pico-agent-mcp-server");
            csilk_json_add_string(info, "version", "1.0.0");
            csilk_json_add_object(res, "serverInfo", info);
            send_result(id_node, res);
        } else if (strcmp(method, "ping") == 0) {
            send_result(id_node, csilk_json_object());
        } else if (strcmp(method, "logging/setLevel") == 0) {
            send_result(id_node, csilk_json_object());
        } else if (strcmp(method, "tools/list") == 0) {
            send_result(id_node, build_tools_list_result());
        } else if (strcmp(method, "tools/call") == 0) {
            pthread_mutex_lock(&s_mcp_call_lock);
            if (s_mcp_call_thread_valid && !s_mcp_call_running) {
                pthread_t prev = s_mcp_call_thread;
                s_mcp_call_thread_valid = false;
                pthread_mutex_unlock(&s_mcp_call_lock);
                pthread_join(prev, NULL);
                pthread_mutex_lock(&s_mcp_call_lock);
            }
            if (s_mcp_call_running) {
                pthread_mutex_unlock(&s_mcp_call_lock);
                send_error(id_node, -32001, "another tools/call is already running");
            } else {
                mcp_call_job_t* job = (mcp_call_job_t*)calloc(1, sizeof(*job));
                if (!job) {
                    pthread_mutex_unlock(&s_mcp_call_lock);
                    send_error(id_node, -32000, "out of memory");
                } else {
                    job->opts = opts;
                    job->id_node = csilk_json_copy((csilk_json_t*)id_node);
                    job->params = params ? csilk_json_copy((csilk_json_t*)params) : NULL;
                    s_mcp_call_cancel = false;
                    s_mcp_call_running = true;
                    id_node_key(id_node, s_mcp_active_id, sizeof(s_mcp_active_id));
                    if (pthread_create(&s_mcp_call_thread, NULL, mcp_tools_call_worker, job) == 0) {
                        s_mcp_call_thread_valid = true;
                        pthread_mutex_unlock(&s_mcp_call_lock);
                    } else {
                        s_mcp_call_running = false;
                        s_mcp_active_id[0] = '\0';
                        pthread_mutex_unlock(&s_mcp_call_lock);
                        csilk_json_free(job->id_node);
                        csilk_json_free(job->params);
                        free(job);
                        send_error(id_node, -32000, "failed to spawn tools/call worker");
                    }
                }
            }
        } else if (strcmp(method, "prompts/list") == 0) {
            handle_prompts_list(&opts, id_node);
        } else if (strcmp(method, "prompts/get") == 0) {
            handle_prompts_get(&opts, id_node, params);
        } else if (strcmp(method, "resources/list") == 0) {
            handle_resources_list(id_node);
        } else if (strcmp(method, "resources/templates/list") == 0) {
            handle_resources_templates_list(id_node);
        } else if (strcmp(method, "resources/read") == 0) {
            handle_resources_read(&opts, id_node, params);
        } else {
            send_error(id_node, -32601, "method not found");
        }
        csilk_json_free(msg);
    }

    free(line);
    pthread_mutex_lock(&s_mcp_call_lock);
    bool join_last = s_mcp_call_thread_valid;
    pthread_t last_thr = s_mcp_call_thread;
    s_mcp_call_thread_valid = false;
    s_mcp_call_cancel = true;
    pthread_mutex_unlock(&s_mcp_call_lock);
    if (join_last) {
        pthread_join(last_thr, NULL);
    }
    pico_local_runtime_shutdown();
    return 0;
}
