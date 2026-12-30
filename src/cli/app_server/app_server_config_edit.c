#include "cli/app_server/app_server_priv.h"
#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"

#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/tools/web_search_tool.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

void
pico_asrv_cfg_compute_version_str(const csilk_json_t* doc, char* out, size_t cap)
{
    uint64_t h = 1469598103934665603ULL;
    if (doc) {
        char* s = csilk_json_serialize(doc, NULL);
        if (s) {
            for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
                h ^= *p;
                h *= 1099511628211ULL;
            }
            free(s);
        }
    }
    snprintf(out, cap, "%016llx", (unsigned long long)h);
}

static void
json_merge_upsert(csilk_json_t* dst, const csilk_json_t* src)
{
    size_t n = csilk_json_object_size(src);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(src, i);
        if (!k || !k[0]) continue;
        const csilk_json_t* sv = csilk_json_get(src, k);
        csilk_json_t*       dv = csilk_json_get_object(dst, k);
        if (sv && csilk_json_is_object(sv) && dv && csilk_json_is_object(dv)) {
            csilk_json_t* merged = csilk_json_copy(dv);
            if (merged) {
                json_merge_upsert(merged, sv);
                csilk_json_replace_object(dst, k, merged);
            }
        } else if (sv) {
            csilk_json_t* vcp = csilk_json_copy((csilk_json_t*)sv);
            if (vcp && !csilk_json_replace_object(dst, k, vcp)) csilk_json_free(vcp);
        }
    }
}

bool
pico_asrv_cfg_apply_dotted_edit_ex(csilk_json_t* doc, const char* key_path, const csilk_json_t* val, bool upsert)
{
    if (!doc || !csilk_json_is_object(doc) || !key_path || !key_path[0] || !val) {
        return false;
    }
    const char* dot = strchr(key_path, '.');
    if (!dot) {
        csilk_json_t* existing = upsert ? csilk_json_get_object(doc, key_path) : NULL;
        if (upsert && existing && csilk_json_is_object(existing) && csilk_json_is_object(val)) {
            csilk_json_t* merged = csilk_json_copy(existing);
            if (!merged) return false;
            json_merge_upsert(merged, val);
            return csilk_json_replace_object(doc, key_path, merged);
        }
        csilk_json_t* vcp = csilk_json_copy((csilk_json_t*)val);
        if (!vcp) return false;
        if (!csilk_json_replace_object(doc, key_path, vcp)) { csilk_json_free(vcp); return false; }
        return true;
    }
    char   head[128];
    size_t hlen = (size_t)(dot - key_path);
    if (hlen == 0 || hlen >= sizeof(head)) return false;
    memcpy(head, key_path, hlen);
    head[hlen] = '\0';
    csilk_json_t* sub = csilk_json_get_object(doc, head);
    csilk_json_t* next_sub = (sub && csilk_json_is_object(sub)) ? csilk_json_copy(sub) : csilk_json_object();
    bool ok = pico_asrv_cfg_apply_dotted_edit_ex(next_sub, dot + 1, val, upsert);
    if (ok) csilk_json_replace_object(doc, head, next_sub);
    else csilk_json_free(next_sub);
    return ok;
}

bool
pico_asrv_cfg_apply_dotted_edit(csilk_json_t* doc, const char* key_path, const csilk_json_t* val)
{
    return pico_asrv_cfg_apply_dotted_edit_ex(doc, key_path, val, false);
}

bool
pico_asrv_cfg_resolve_write_path(app_server_t* srv, const char* requested, char* out, size_t cap)
{
    char home_raw[PATH_MAX] = {0};
    char home_real[PATH_MAX] = {0};
    (void)pico_cfg_get_pico_home(home_raw, sizeof(home_raw));
    if (home_raw[0] && !realpath(home_raw, home_real)) {
        snprintf(home_real, sizeof(home_real), "%s", home_raw);
    }
    if (!requested || !requested[0]) {
        if (!home_real[0]) return false;
        return snprintf(out, cap, "%s/config.json", home_real) < (int)cap;
    }
    if (strstr(requested, "..") != NULL) {
        return false;
    }
    char ws_raw[PATH_MAX] = {0};
    char ws_real[PATH_MAX] = {0};
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_raw, sizeof(ws_raw), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    if (ws_raw[0] && !realpath(ws_raw, ws_real)) {
        snprintf(ws_real, sizeof(ws_real), "%s", ws_raw);
    }
    const char* slash = strrchr(requested, '/');
    if (!slash || strcmp(slash + 1, "config.json") != 0 || slash == requested) {
        return false;
    }
    struct stat lst;
    if (lstat(requested, &lst) == 0 && S_ISLNK(lst.st_mode)) {
        return false;
    }
    size_t plen = (size_t)(slash - requested);
    char   parent_raw[PATH_MAX];
    if (plen >= sizeof(parent_raw)) return false;
    memcpy(parent_raw, requested, plen);
    parent_raw[plen] = '\0';
    char parent_real[PATH_MAX] = {0};
    if (!realpath(parent_raw, parent_real)) {
        snprintf(parent_real, sizeof(parent_real), "%s", parent_raw);
    }
    char expected_ws_dir[PATH_MAX + 32] = {0};
    if (ws_real[0]) {
        snprintf(expected_ws_dir, sizeof(expected_ws_dir), "%s/.pico-agent", ws_real);
    }
    bool ok_home = (home_real[0] && strcmp(parent_real, home_real) == 0);
    bool ok_ws = (expected_ws_dir[0] && strcmp(parent_real, expected_ws_dir) == 0);
    if (!ok_home && !ok_ws) {
        return false;
    }
    return snprintf(out, cap, "%s/config.json", parent_real) < (int)cap;
}

void
pico_asrv_cfg_reload_into_srv(app_server_t* srv)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws[PATH_MAX], prof[64];
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(prof, sizeof(prof), "%s", srv->profile);
    pico_coding_config_load_opts_t lopts = {
        .strict = srv->strict_config,
        .ignore_user_config = srv->ignore_user_config,
        .ignore_rules = srv->ignore_rules,
    };
    pthread_mutex_unlock(&srv->state_lock);

    pico_coding_config_t next_cfg;
    char                 err[256] = {0};
    if (pico_coding_config_load_ex(ws, prof[0] ? prof : NULL, &lopts, &next_cfg, err, sizeof(err)) != 0) {
        return;
    }
    coding_exec_policy_set_rules(next_cfg.exec_rules, next_cfg.exec_rule_count);
    coding_hooks_set_with_plugins(&next_cfg.hooks);
    if (next_cfg.has_hooks_enabled) {
        coding_hooks_set_enabled(next_cfg.hooks_enabled);
    }
    if (next_cfg.has_mcp_pool) {
        coding_local_mcp_set_pool_enabled(next_cfg.mcp_pool);
    }
    if (next_cfg.has_mcp_lazy_startup) {
        coding_local_mcp_set_lazy_startup(next_cfg.mcp_lazy_startup);
    }
    pico_coding_config_apply_lsp_runtime(&next_cfg);
    pthread_mutex_lock(&srv->state_lock);
    srv->coding_cfg = next_cfg;
    pthread_mutex_unlock(&srv->state_lock);
}

void
app_srv_handle_config_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (!params || !csilk_json_is_object(params)) {
        app_srv_send_error_with_id(srv, id_node, -32602, "params object required");
        return;
    }
    /* Validate requested mutations against enterprise requirements before taking lock */
    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, false, NULL, 0) == 0 && reqs->loaded) {
                const char* req_sb = csilk_json_get_string(params, "sandbox_mode");
                if (req_sb && req_sb[0]) {
                    ai_sandbox_mode_t m = ai_sandbox_mode_from_string(req_sb);
                    if (!pico_coding_requirements_allows_sandbox(reqs, m)) {
                        char emsg[256];
                        snprintf(emsg,
                                 sizeof(emsg),
                                 "sandbox_mode '%s' is disallowed by requirements (%.160s)",
                                 ai_sandbox_mode_to_string(m),
                                 reqs->source_path);
                        free(reqs);
                        app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                        return;
                    }
                }
                const char* req_ap = csilk_json_get_string(params, "approval_policy");
                if (req_ap && req_ap[0]) {
                    ai_approval_policy_t p = ai_approval_policy_from_string(req_ap);
                    if (!pico_coding_requirements_allows_approval(reqs, p)) {
                        char emsg[256];
                        snprintf(emsg,
                                 sizeof(emsg),
                                 "approval_policy '%s' is disallowed by requirements (%.160s)",
                                 ai_approval_policy_to_string(p),
                                 reqs->source_path);
                        free(reqs);
                        app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                        return;
                    }
                }
                const csilk_json_t* req_ws = csilk_json_get(params, "web_search");
                if (req_ws && csilk_json_is_bool(req_ws)) {
                    const char* target_wm = csilk_json_bool_value(req_ws) ? "live" : "disabled";
                    if (!pico_coding_requirements_allows_web_search(reqs, target_wm)) {
                        char emsg[256];
                        snprintf(emsg,
                                 sizeof(emsg),
                                 "web_search mode '%s' is disallowed by requirements (%.160s)",
                                 target_wm,
                                 reqs->source_path);
                        free(reqs);
                        app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                        return;
                    }
                }
                const csilk_json_t* req_sna = csilk_json_get(params, "sandbox_network_access");
                if (req_sna && csilk_json_is_bool(req_sna) &&
                    !pico_coding_requirements_allows_sandbox_network(
                        reqs, csilk_json_bool_value(req_sna))) {
                    char emsg[256];
                    snprintf(emsg,
                             sizeof(emsg),
                             "sandbox_network_access=true is disallowed by requirements (%.160s)",
                             reqs->source_path);
                    free(reqs);
                    app_srv_send_error_with_id(srv, id_node, -32003, emsg);
                    return;
                }
            }
            free(reqs);
        }
    }
    {
        const csilk_json_t* v;
        if ((v = csilk_json_get(params, "auto_continue")) != NULL &&
            !pico_cfg_validate_auto_continue_json(v)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "auto_continue: expected boolean");
            return;
        }
        if ((v = csilk_json_get(params, "max_segments")) != NULL &&
            !pico_cfg_validate_max_segments_json(v)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "max_segments: expected integer 1..100");
            return;
        }
        if ((v = csilk_json_get(params, "task_timeout_sec")) != NULL &&
            !pico_cfg_validate_task_timeout_sec_json(v)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "task_timeout_sec: expected integer 0..604800");
            return;
        }
        if ((v = csilk_json_get(params, "task_token_budget")) != NULL &&
            !pico_cfg_validate_task_token_budget_json(v)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "task_token_budget: expected non-negative integer");
            return;
        }
        if ((v = csilk_json_get(params, "task_cost_budget_usd")) != NULL &&
            !pico_cfg_validate_task_cost_budget_usd_json(v)) {
            app_srv_send_error_with_id(srv, id_node, -32602, "task_cost_budget_usd: expected finite number >= 0");
            return;
        }
    }
    pthread_mutex_lock(&srv->state_lock);
    {
        const csilk_json_t* v;
        if ((v = csilk_json_get(params, "auto_continue")) != NULL) {
            srv->coding_cfg.auto_continue = csilk_json_bool_value(v);
        }
        if ((v = csilk_json_get(params, "max_segments")) != NULL) {
            srv->coding_cfg.max_segments = (int)csilk_json_number_value(v);
        }
        if ((v = csilk_json_get(params, "task_timeout_sec")) != NULL) {
            srv->coding_cfg.task_timeout_sec = (int)csilk_json_number_value(v);
        }
        if ((v = csilk_json_get(params, "task_token_budget")) != NULL) {
            srv->coding_cfg.task_token_budget = (int)csilk_json_number_value(v);
        }
        if ((v = csilk_json_get(params, "task_cost_budget_usd")) != NULL) {
            srv->coding_cfg.task_cost_budget_usd = csilk_json_number_value(v);
        }
    }
    const char* s = csilk_json_get_string(params, "sandbox_mode");
    if (s && s[0]) {
        srv->sandbox = ai_sandbox_mode_from_string(s);
    }
    s = csilk_json_get_string(params, "approval_policy");
    if (s && s[0]) {
        srv->approval = ai_approval_policy_from_string(s);
    }
    s = csilk_json_get_string(params, "provider");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.provider, sizeof(srv->coding_cfg.provider), "%s", s);
    }
    s = csilk_json_get_string(params, "model");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.model, sizeof(srv->coding_cfg.model), "%s", s);
    }
    s = csilk_json_get_string(params, "reasoning_effort");
    if (s && s[0]) {
        snprintf(srv->coding_cfg.reasoning_effort, sizeof(srv->coding_cfg.reasoning_effort), "%s", s);
    }
    s = csilk_json_get_string(params, "service_tier");
    if (s) {
        if (!s[0] || strcasecmp(s, "auto") == 0 || strcasecmp(s, "default") == 0 ||
            strcasecmp(s, "off") == 0) {
            srv->coding_cfg.service_tier[0] = '\0';
        } else if (strcasecmp(s, "fast") == 0 || strcasecmp(s, "on") == 0) {
            snprintf(srv->coding_cfg.service_tier, sizeof(srv->coding_cfg.service_tier), "fast");
        } else if (strcasecmp(s, "priority") == 0) {
            snprintf(srv->coding_cfg.service_tier, sizeof(srv->coding_cfg.service_tier), "priority");
        } else if (strcasecmp(s, "flex") == 0) {
            snprintf(srv->coding_cfg.service_tier, sizeof(srv->coding_cfg.service_tier), "flex");
        }
        coding_context_set_model_wire_opts(srv->coding_cfg.service_tier, NULL);
    }
    s = csilk_json_get_string(params, "model_reasoning_summary");
    if (s && s[0]) {
        if (strcasecmp(s, "auto") == 0 || strcasecmp(s, "concise") == 0 ||
            strcasecmp(s, "detailed") == 0 || strcasecmp(s, "none") == 0) {
            snprintf(srv->coding_cfg.model_reasoning_summary,
                     sizeof(srv->coding_cfg.model_reasoning_summary),
                     "%s",
                     s);
            coding_context_set_model_wire_opts(NULL, srv->coding_cfg.model_reasoning_summary);
        }
    }
    s = csilk_json_get_string(params, "personality");
    if (s && s[0]) {
        if (strcasecmp(s, "friendly") == 0) {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "friendly");
        } else if (strcasecmp(s, "terse") == 0) {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "terse");
        } else {
            snprintf(srv->coding_cfg.personality, sizeof(srv->coding_cfg.personality), "pragmatic");
        }
        coding_context_set_overrides(srv->coding_cfg.personality, NULL, NULL);
    }
    s = csilk_json_get_string(params, "developer_instructions");
    if (s) {
        snprintf(srv->coding_cfg.developer_instructions,
                 sizeof(srv->coding_cfg.developer_instructions),
                 "%s",
                 s);
        coding_context_set_overrides(NULL, srv->coding_cfg.developer_instructions, NULL);
    }
    const csilk_json_t* hk_n = csilk_json_get(params, "hooks_enabled");
    if (hk_n && csilk_json_is_bool(hk_n)) {
        coding_hooks_set_enabled(csilk_json_bool_value(hk_n));
    }
    const csilk_json_t* mp_n = csilk_json_get(params, "mcp_pool");
    if (mp_n && csilk_json_is_bool(mp_n)) {
        coding_local_mcp_set_pool_enabled(csilk_json_bool_value(mp_n));
    }
    const csilk_json_t* lsp_n = csilk_json_get(params, "lsp_enabled");
    if (lsp_n && csilk_json_is_bool(lsp_n)) {
        coding_lsp_set_enabled(csilk_json_bool_value(lsp_n));
    }
    const csilk_json_t* ws_n = csilk_json_get(params, "web_search");
    if (ws_n && csilk_json_is_bool(ws_n)) {
        bool bv = csilk_json_bool_value(ws_n);
        srv->enable_web_search = bv;
        if (bv) {
            if (strcmp(ai_web_search_get_mode(), "disabled") == 0) {
                ai_web_search_set_mode("live");
            }
        } else {
            ai_web_search_set_mode("disabled");
        }
    }
    const csilk_json_t* sna_n = csilk_json_get(params, "sandbox_network_access");
    if (sna_n && csilk_json_is_bool(sna_n)) {
        bool bv = csilk_json_bool_value(sna_n);
        srv->coding_cfg.has_sandbox_network = true;
        srv->coding_cfg.sandbox_network_access = bv;
        coding_sandbox_set_default_network_access(bv);
    }
    s = csilk_json_get_string(params, "model_verbosity");
    if (s && s[0]) {
        if (strcasecmp(s, "low") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "low");
        } else if (strcasecmp(s, "medium") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "medium");
        } else if (strcasecmp(s, "high") == 0) {
            snprintf(srv->coding_cfg.model_verbosity, sizeof(srv->coding_cfg.model_verbosity), "high");
        } else if (strcasecmp(s, "default") == 0 || strcasecmp(s, "auto") == 0) {
            srv->coding_cfg.model_verbosity[0] = '\0';
        }
        coding_context_set_verbosity(srv->coding_cfg.model_verbosity);
    }
    s = csilk_json_get_string(params, "subagent_auto_mode");
    if (s && s[0] && coding_subagent_auto_mode_is_valid(s)) {
        coding_subagent_auto_mode_t am = coding_subagent_auto_mode_from_string(s);
        const char*                 norm = coding_subagent_auto_mode_to_string(am);
        srv->coding_cfg.has_subagent_auto_mode = true;
        snprintf(srv->coding_cfg.subagent_auto_mode,
                 sizeof(srv->coding_cfg.subagent_auto_mode),
                 "%s",
                 norm);
        coding_subagent_set_auto_mode(am);
    }
    const csilk_json_t* pdmb_n = csilk_json_get(params, "project_doc_max_bytes");
    if (pdmb_n && csilk_json_is_number(pdmb_n)) {
        int v = (int)csilk_json_as_int64(pdmb_n, 0);
        if (v >= 4096 && v <= 131072) {
            srv->coding_cfg.project_doc_max_bytes = v;
            coding_context_set_doc_config((size_t)v,
                                          srv->coding_cfg.project_doc_fallback_filenames,
                                          srv->coding_cfg.project_doc_fallback_count);
        }
    }
    const csilk_json_t* dirs_n = csilk_json_get_array(params, "add_dirs");
    if (dirs_n && csilk_json_is_array(dirs_n)) {
        char   valid_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
        size_t valid_cnt = 0;
        char   dir_err[128] = {0};
        if (!app_srv_validate_add_dirs(srv, dirs_n, valid_dirs, &valid_cnt, dir_err, sizeof(dir_err))) {
            pthread_mutex_unlock(&srv->state_lock);
            app_srv_send_error_with_id(srv, id_node, -32003, dir_err[0] ? dir_err : "invalid add_dirs");
            return;
        }
        srv->extra_writable_dir_count = valid_cnt;
        for (size_t i = 0; i < valid_cnt; i++) {
            snprintf(srv->extra_writable_dirs[i], PATH_MAX, "%s", valid_dirs[i]);
        }
    }
    pthread_mutex_unlock(&srv->state_lock);
    app_srv_handle_config_read(srv, id_node, NULL);
}
