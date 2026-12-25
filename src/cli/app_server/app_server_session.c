#include "cli/app_server/app_server_priv.h"
#include "cli/session/coding_session.h"

#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/subagent/coding_subagent.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void
app_srv_handle_session_reset(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32001, "cannot reset session while a turn is running");
        return;
    }
    char old_sid[64];
    char ws_copy[PATH_MAX];
    snprintf(old_sid, sizeof(old_sid), "%s", srv->session_id);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    csilk_json_free(srv->history);
    srv->history = csilk_json_array();
    pico_cli_session_generate_id(srv->session_id, sizeof(srv->session_id));
    srv->session_gen++;
    srv->session_title[0] = '\0';
    srv->last_prompt_tokens = 0;
    srv->compact_count = 0;
    srv->active_plan_json[0] = '\0';
    ai_approval_session_cache_clear(&srv->approval_cache);
    char sid_copy[64];
    snprintf(sid_copy, sizeof(sid_copy), "%s", srv->session_id);
    pthread_mutex_unlock(&srv->state_lock);
    if (old_sid[0]) {
        coding_hooks_run_session_end(ws_copy, old_sid, "reset");
    }
    char* hook_ctx = NULL;
    coding_hooks_run_session_start(ws_copy, sid_copy, "reset", &hook_ctx);
    coding_subagent_shutdown_all();

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "session_id", sid_copy);
    csilk_json_add_string(res, "threadId", sid_copy);
    if (hook_ctx && hook_ctx[0]) {
        csilk_json_add_string(res, "session_start_context", hook_ctx);
    }
    free(hook_ctx);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_list(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char ws_copy[PATH_MAX];
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    pico_cli_session_meta_t items[24];
    int                     cnt = pico_cli_session_list(ws_copy, items, 24);
    csilk_json_t*           arr = csilk_json_array();
    for (int i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", items[i].id);
        csilk_json_add_string(o, "title", items[i].title);
        if (items[i].git_branch[0]) {
            csilk_json_add_string(o, "git_branch", items[i].git_branch);
        }
        if (items[i].git_commit[0]) {
            csilk_json_add_string(o, "git_commit", items[i].git_commit);
        }
        if (items[i].forked_from[0]) {
            csilk_json_add_string(o, "forked_from", items[i].forked_from);
        }
        csilk_json_add_number(o, "message_count", (double)items[i].message_count);
        csilk_json_add_number(o, "created_at", (double)items[i].created_at);
        csilk_json_add_number(o, "updated_at", (double)items[i].updated_at);
        csilk_json_add_number(o, "total_tokens", (double)items[i].total_tokens);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "sessions", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_resume(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    if ((!sid || !sid[0]) && params) {
        sid = csilk_json_get_string(params, "threadId");
    }
    if (!sid || !sid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "session_id is required");
        return;
    }
    pico_cli_session_meta_t meta;
    csilk_json_t*           hist = NULL;
    if (pico_cli_session_load(sid, &meta, &hist) != 0 || !hist) {
        csilk_json_free(hist);
        app_srv_send_error_with_id(srv, id_node, -32004, "session not found");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        csilk_json_free(hist);
        app_srv_send_error_with_id(srv, id_node, -32001, "cannot resume session while a turn is running");
        return;
    }
    csilk_json_free(srv->history);
    srv->history = hist;
    srv->session_gen++;
    srv->last_prompt_tokens = meta.last_prompt_tokens;
    srv->compact_count = meta.compact_count;
    srv->active_plan_json[0] = '\0';
    ai_approval_session_cache_clear(&srv->approval_cache);
    pico_undo_stack_clear(&srv->undo_stack);
    snprintf(srv->session_id, sizeof(srv->session_id), "%s", meta.id);
    snprintf(srv->session_title, sizeof(srv->session_title), "%s", meta.title);
    size_t mc = csilk_json_array_size(srv->history);
    int    eff_cw = coding_compact_resolve_context_window_for_model(
        srv->coding_cfg.context_window,
        meta.model[0] ? meta.model : srv->coding_cfg.model);
    size_t est_tok = coding_compact_estimate_history_tokens(srv->history);
    size_t eff_tok = coding_compact_effective_context_tokens(est_tok, srv->last_prompt_tokens);
    int    ctx_pct = (int)((eff_tok * 100) / (size_t)eff_cw);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "id", meta.id);
    csilk_json_add_number(res, "message_count", (double)mc);
    csilk_json_add_number(res, "context_tokens", (double)eff_tok);
    csilk_json_add_int(res, "context_window", eff_cw);
    csilk_json_add_int(res, "context_pct", ctx_pct);
    csilk_json_add_int(res, "compact_count", meta.compact_count);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_fork(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    if ((!sid || !sid[0]) && params) {
        sid = csilk_json_get_string(params, "threadId");
    }
    if (!sid || !sid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "session_id is required");
        return;
    }
    pico_cli_session_meta_t meta;
    csilk_json_t*           hist = NULL;
    if (pico_cli_session_fork(sid, &meta, &hist) != 0 || !hist) {
        csilk_json_free(hist);
        app_srv_send_error_with_id(srv, id_node, -32004, "failed to fork session");
        return;
    }
    size_t mc = csilk_json_array_size(hist);
    csilk_json_free(hist);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "id", meta.id);
    csilk_json_add_number(res, "message_count", (double)mc);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_search(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* query = params ? csilk_json_get_string(params, "query") : NULL;
    bool        all = params ? csilk_json_as_bool(csilk_json_get(params, "all"), false) : false;
    char        ws[PATH_MAX];
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);

    pico_cli_session_meta_t items[64];
    int n = pico_cli_session_list(all ? NULL : ws, items, 64);
    if (n < 0) n = 0;

    csilk_json_t* arr = csilk_json_array();
    for (int i = 0; i < n; i++) {
        const char* matched_in = NULL;
        if (!query || !query[0]) {
            matched_in = "all";
        } else if (strcasestr(items[i].title, query) != NULL) {
            matched_in = "title";
        } else if (strcasestr(items[i].id, query) != NULL) {
            matched_in = "id";
        } else if (strcasestr(items[i].workspace_root, query) != NULL) {
            matched_in = "workspace";
        } else {
            pico_cli_session_meta_t m2;
            csilk_json_t*           hist = NULL;
            if (pico_cli_session_load(items[i].id, &m2, &hist) == 0 && hist) {
                size_t mc = csilk_json_array_size(hist);
                for (size_t mi = 0; mi < mc; mi++) {
                    const csilk_json_t* msg = csilk_json_array_get(hist, mi);
                    const char* content = msg ? csilk_json_get_string(msg, "content") : NULL;
                    if (content && strcasestr(content, query) != NULL) {
                        matched_in = "message";
                        break;
                    }
                }
            }
            csilk_json_free(hist);
        }
        if (!matched_in) continue;
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", items[i].id);
        csilk_json_add_string(o, "title", items[i].title);
        csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
        csilk_json_add_int(o, "message_count", items[i].message_count);
        csilk_json_add_int(o, "total_tokens", items[i].total_tokens);
        csilk_json_add_int(o, "updated_at", items[i].updated_at);
        csilk_json_add_string(o, "matched_in", matched_in);
        csilk_json_array_append(arr, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "sessions", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_export(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    char        sid[64] = {0};
    char        ws[PATH_MAX] = {0};
    char        model[128] = {0};
    csilk_json_t* hist = NULL;
    if (req_sid && req_sid[0]) {
        pico_cli_session_meta_t meta;
        if (pico_cli_session_load(req_sid, &meta, &hist) != 0 || !hist) {
            csilk_json_free(hist);
            app_srv_send_error_with_id(srv, id_node, -32004, "session not found");
            return;
        }
        snprintf(sid, sizeof(sid), "%s", meta.id);
        snprintf(ws, sizeof(ws), "%s", meta.workspace_root);
        snprintf(model, sizeof(model), "%s", meta.model);
    } else {
        pthread_mutex_lock(&srv->state_lock);
        snprintf(sid, sizeof(sid), "%s", srv->session_id);
        snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
        snprintf(model, sizeof(model), "%s", srv->coding_cfg.model);
        hist = srv->history ? csilk_json_copy(srv->history) : csilk_json_array();
        pthread_mutex_unlock(&srv->state_lock);
    }

    char tmp_path[] = "/tmp/pico-export-XXXXXX";
    int  fd = mkstemp(tmp_path);
    if (fd < 0) {
        csilk_json_free(hist);
        app_srv_send_error_with_id(srv, id_node, -32000, "failed to create temp file");
        return;
    }
    close(fd);
    int erc = pico_cli_export_markdown(tmp_path, ws, model, hist);
    csilk_json_free(hist);
    if (erc != 0) {
        unlink(tmp_path);
        app_srv_send_error_with_id(srv, id_node, -32000, "failed to export session markdown");
        return;
    }
    char* md = NULL;
    FILE* fp = fopen(tmp_path, "rb");
    if (fp) {
        if (fseek(fp, 0, SEEK_END) == 0) {
            long sz = ftell(fp);
            if (sz >= 0 && sz <= 4 * 1024 * 1024) {
                rewind(fp);
                md = (char*)malloc((size_t)sz + 1);
                if (md) {
                    size_t got = fread(md, 1, (size_t)sz, fp);
                    md[got] = '\0';
                }
            }
        }
        fclose(fp);
    }
    unlink(tmp_path);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "session_id", sid);
    csilk_json_add_string(res, "markdown", md ? md : "");
    free(md);
    app_srv_send_result_with_id(srv, id_node, res);
}
