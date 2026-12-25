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

void
mcp_handle_prompts_list(const mcp_srv_opts_t* opts, const csilk_json_t* id_node)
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
    mcp_send_result(id_node, res);
}

void
mcp_handle_prompts_get(const mcp_srv_opts_t* opts,
                   const csilk_json_t*   id_node,
                   const csilk_json_t*   params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        mcp_send_error(id_node, -32602, "params.name is required");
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
            int n = (strcmp(k, "arguments") == 0)
                        ? snprintf(line_buf + pos, sizeof(line_buf) - (size_t)pos, " %s", vs)
                        : snprintf(line_buf + pos, sizeof(line_buf) - (size_t)pos, " %s=%s", k, vs);
            if (n < 0 || pos + n >= (int)sizeof(line_buf)) {
                pos = (int)sizeof(line_buf) - 1;
                break;
            }
            pos += n;
        }
    }
    char  out_name[128] = {0};
    char  err_buf[256] = {0};
    char* expanded = coding_prompts_expand(ws_real, line_buf, out_name, sizeof(out_name), err_buf, sizeof(err_buf));
    if (!expanded) {
        mcp_send_error(id_node, -32602, err_buf[0] ? err_buf : "prompt not found");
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
    mcp_send_result(id_node, res);
}

void
mcp_handle_resources_list(const csilk_json_t* id_node)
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
    mcp_send_result(id_node, res);
}

void
mcp_handle_resources_read(const mcp_srv_opts_t* opts,
                      const csilk_json_t*   id_node,
                      const csilk_json_t*   params)
{
    const char* uri = params ? csilk_json_get_string(params, "uri") : NULL;
    if (!uri || !uri[0]) {
        mcp_send_error(id_node, -32602, "params.uri is required");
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
        mcp_send_error(id_node, -32602, "unknown resource URI");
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
    mcp_send_result(id_node, res);
}

void
mcp_send_result(const csilk_json_t* id_node, csilk_json_t* result)
{
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "jsonrpc", "2.0");
    if (id_node) {
        csilk_json_add_object(resp, "id", csilk_json_copy(id_node));
    } else {
        csilk_json_add_null(resp, "id");
    }
    csilk_json_add_object(resp, "result", result ? result : csilk_json_object());
    mcp_send_json_line(resp);
    csilk_json_free(resp);
}

void
mcp_send_error(const csilk_json_t* id_node, int code, const char* msg)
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
    mcp_send_json_line(resp);
    csilk_json_free(resp);
}


