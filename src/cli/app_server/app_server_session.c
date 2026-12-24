#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void
app_srv_handle_session_reset(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    char old_sid[64];
    char ws_copy[PATH_MAX];
    snprintf(old_sid, sizeof(old_sid), "%s", srv->session_id);
    snprintf(ws_copy, sizeof(ws_copy), "%s", srv->workspace_root);
    csilk_json_free(srv->history);
    srv->history = csilk_json_array();
    pico_cli_session_generate_id(srv->session_id, sizeof(srv->session_id));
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
    csilk_json_free(srv->history);
    srv->history = hist;
    srv->last_prompt_tokens = meta.last_prompt_tokens;
    srv->compact_count = meta.compact_count;
    srv->active_plan_json[0] = '\0';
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

void
app_srv_handle_session_checkpoints(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* arr = csilk_json_array();
    size_t        tc = srv->undo_stack.turn_count;
    for (size_t i = tc; i > 0; i--) {
        const pico_undo_turn_t* t = &srv->undo_stack.turns[i - 1];
        csilk_json_t*           o = csilk_json_object();
        csilk_json_add_int(o, "index", (int64_t)(i - 1));
        csilk_json_add_string(o, "label", t->label[0] ? t->label : "(file edits)");
        csilk_json_add_int(o, "file_count", (int64_t)t->count);
        csilk_json_add_int(o, "history_len_before", (int64_t)t->history_len_before);
        csilk_json_array_append(arr, o);
    }
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "checkpoints", arr);
    csilk_json_add_int(res, "total", (int64_t)tc);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_rewind(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32001, "cannot rewind while a turn is running");
        return;
    }
    int64_t target_raw = 0;
    if (params && csilk_json_get(params, "target_count")) {
        target_raw = csilk_json_as_int64(csilk_json_get(params, "target_count"), 0);
    } else if (params && csilk_json_get(params, "numTurns")) {
        int64_t nturns = csilk_json_as_int64(csilk_json_get(params, "numTurns"), 0);
        int64_t cur = (int64_t)srv->undo_stack.turn_count;
        target_raw = (nturns > 0 && cur > nturns) ? (cur - nturns) : 0;
    }
    size_t  target_count = target_raw > 0 ? (size_t)target_raw : 0;
    char    summary[512] = {0};
    size_t  hlen = srv->history ? csilk_json_array_size(srv->history) : 0;
    int     restored = pico_undo_rewind_to(
        &srv->undo_stack, target_count, summary, sizeof(summary), &hlen);
    if (restored > 0 && srv->history && hlen < csilk_json_array_size(srv->history)) {
        csilk_json_t* next = csilk_json_array();
        for (size_t i = 0; i < hlen; i++) {
            csilk_json_t* it = csilk_json_array_get(srv->history, i);
            if (it) {
                csilk_json_array_append(next, csilk_json_copy(it));
            }
        }
        csilk_json_free(srv->history);
        srv->history = next;
    }
    size_t mc = srv->history ? csilk_json_array_size(srv->history) : 0;
    size_t tc = srv->undo_stack.turn_count;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_int(res, "restored", restored);
    csilk_json_add_string(res, "summary", summary);
    csilk_json_add_int(res, "turn_count", (int64_t)tc);
    csilk_json_add_int(res, "message_count", (int64_t)mc);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_compact(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32001, "cannot compact while a turn is running");
        return;
    }
    csilk_json_t* hcopy = csilk_json_copy(srv->history);
    char          prov[64];
    char          mod[128];
    char          ws[PATH_MAX];
    char          sid[64];
    char          plan_json[4096];
    char          touched[2048];
    int           cfg_cw = srv->coding_cfg.context_window;
    snprintf(prov, sizeof(prov), "%s", srv->coding_cfg.provider);
    snprintf(mod, sizeof(mod), "%s", srv->coding_cfg.model);
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    snprintf(sid, sizeof(sid), "%s", srv->session_id);
    snprintf(plan_json, sizeof(plan_json), "%s", srv->active_plan_json);
    pico_undo_format_touched_files(&srv->undo_stack, touched, sizeof(touched));
    pthread_mutex_unlock(&srv->state_lock);

    const char*         focus = params ? csilk_json_get_string(params, "focus") : NULL;
    const csilk_json_t* llm_node = params ? csilk_json_get(params, "use_llm") : NULL;
    bool                use_llm = llm_node ? csilk_json_as_bool(llm_node, true) : true;

    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    copts.focus = (focus && focus[0]) ? focus : NULL;
    copts.provider = prov;
    copts.model = mod;
    copts.workspace_root = ws;
    copts.session_id = sid;
    copts.active_plan_json = plan_json;
    copts.modified_files_summary = touched;
    copts.context_window = cfg_cw;
    copts.keep_min_messages = 4;
    copts.allow_llm = use_llm;
    copts.run_hooks = true;
    copts.cancel_token = &srv->shutdown_requested;

    coding_compact_result_t cres;
    memset(&cres, 0, sizeof(cres));
    if (hcopy) {
        (void)coding_compact_history(&hcopy, &copts, &cres);
    }

    int    eff_cw = coding_compact_resolve_context_window_for_model(cfg_cw, mod);
    size_t mc = 0;
    size_t est_tok = 0;
    int    last_pt = 0;
    pthread_mutex_lock(&srv->state_lock);
    if (cres.compacted && hcopy) {
        csilk_json_free(srv->history);
        srv->history = hcopy;
        hcopy = NULL;
        srv->compact_count++;
        srv->last_prompt_tokens = 0;
        pico_cli_session_meta_t smeta;
        memset(&smeta, 0, sizeof(smeta));
        snprintf(smeta.id, sizeof(smeta.id), "%s", srv->session_id);
        snprintf(smeta.title, sizeof(smeta.title), "%s", srv->session_title);
        snprintf(smeta.workspace_root, sizeof(smeta.workspace_root), "%s", srv->workspace_root);
        snprintf(smeta.provider, sizeof(smeta.provider), "%s", srv->coding_cfg.provider);
        snprintf(smeta.model, sizeof(smeta.model), "%s", srv->coding_cfg.model);
        snprintf(smeta.reasoning_effort, sizeof(smeta.reasoning_effort), "%s", srv->coding_cfg.reasoning_effort);
        smeta.sandbox = srv->sandbox;
        smeta.approval = srv->approval;
        smeta.updated_at = (int64_t)time(NULL);
        smeta.compact_count = srv->compact_count;
        smeta.last_prompt_tokens = srv->last_prompt_tokens;
        pico_cli_session_save(&smeta, srv->history);
    }
    mc = srv->history ? csilk_json_array_size(srv->history) : 0;
    est_tok = coding_compact_estimate_history_tokens(srv->history);
    last_pt = srv->last_prompt_tokens;
    pthread_mutex_unlock(&srv->state_lock);
    csilk_json_free(hcopy);

    size_t eff_tok = coding_compact_effective_context_tokens(est_tok, last_pt);
    int    ctx_pct = (int)((eff_tok * 100) / (size_t)eff_cw);
    if (ctx_pct > 100) {
        ctx_pct = 100;
    }

    if (cres.compacted) {
        app_srv_emit_session_compacted(srv,
                               sid,
                               cres.trigger_name,
                               cres.strategy_name,
                               cres.messages_compacted,
                               cres.tokens_before,
                               cres.tokens_after,
                               cres.summary);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "compacted", cres.compacted);
    csilk_json_add_bool(res, "blocked_by_hook", cres.blocked_by_hook);
    csilk_json_add_string(res, "block_reason", cres.block_reason);
    csilk_json_add_string(res, "trigger", cres.trigger_name[0] ? cres.trigger_name : "manual");
    csilk_json_add_string(res, "strategy", cres.strategy_name[0] ? cres.strategy_name : "none");
    csilk_json_add_number(res, "message_count", (double)mc);
    csilk_json_add_number(res, "messages_before", (double)cres.messages_before);
    csilk_json_add_number(res, "messages_compacted", (double)cres.messages_compacted);
    csilk_json_add_number(res, "tokens_before", (double)cres.tokens_before);
    csilk_json_add_number(res, "tokens_after", (double)cres.tokens_after);
    csilk_json_add_int(res, "context_window", eff_cw);
    csilk_json_add_int(res, "context_pct", ctx_pct);
    csilk_json_add_bool(res, "used_llm", cres.strategy == CODING_COMPACT_STRATEGY_LLM);
    if (cres.summary && cres.summary[0]) {
        csilk_json_add_string(res, "summary", cres.summary);
    }
    coding_compact_result_free(&cres);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_undo(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    if (srv->turn_running) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32001, "cannot undo while a turn is running");
        return;
    }
    char   summary[512] = {0};
    size_t hlen = srv->history ? csilk_json_array_size(srv->history) : 0;
    int    cnt = pico_undo_pop_and_restore(&srv->undo_stack, summary, sizeof(summary), &hlen);
    if (cnt > 0 && srv->history && hlen < csilk_json_array_size(srv->history)) {
        csilk_json_t* next = csilk_json_array();
        for (size_t i = 0; i < hlen; i++) {
            csilk_json_t* it = csilk_json_array_get(srv->history, i);
            if (it) {
                csilk_json_array_append(next, csilk_json_copy(it));
            }
        }
        csilk_json_free(srv->history);
        srv->history = next;
    }
    size_t mc = srv->history ? csilk_json_array_size(srv->history) : 0;
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "restored", (double)cnt);
    csilk_json_add_string(res, "summary", summary);
    csilk_json_add_number(res, "message_count", (double)mc);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_rename(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* title = params ? csilk_json_get_string(params, "title") : NULL;
    if ((!title || !title[0]) && params) {
        title = csilk_json_get_string(params, "name");
    }
    if (!title || !title[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "title (or name) is required");
        return;
    }
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    if ((!sid || !sid[0]) && params) {
        sid = csilk_json_get_string(params, "threadId");
    }
    pthread_mutex_lock(&srv->state_lock);
    char target_id[64];
    snprintf(target_id, sizeof(target_id), "%s", (sid && sid[0]) ? sid : srv->session_id);
    bool is_current = (strcmp(target_id, srv->session_id) == 0);
    if (is_current) {
        snprintf(srv->session_title, sizeof(srv->session_title), "%s", title);
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (pico_cli_session_rename(target_id, title) != 0 && !is_current) {
        app_srv_send_error_with_id(srv, id_node, -32004, "session not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "id", target_id);
    csilk_json_add_string(res, "threadId", target_id);
    csilk_json_add_string(res, "title", title);
    csilk_json_add_string(res, "name", title);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_read(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_id = params ? csilk_json_get_string(params, "threadId") : NULL;
    if ((!req_id || !req_id[0]) && params) {
        req_id = csilk_json_get_string(params, "session_id");
    }
    bool include_turns = params ? csilk_json_as_bool(csilk_json_get(params, "includeTurns"), true) : true;

    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    csilk_json_t* hist = NULL;
    bool          is_current = false;

    pthread_mutex_lock(&srv->state_lock);
    const char* target = (req_id && req_id[0]) ? req_id : srv->session_id;
    if (strcmp(target, srv->session_id) == 0) {
        is_current = true;
        snprintf(meta.id, sizeof(meta.id), "%s", srv->session_id);
        snprintf(meta.title, sizeof(meta.title), "%s", srv->session_title);
        snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", srv->workspace_root);
        snprintf(meta.provider, sizeof(meta.provider), "%s", srv->coding_cfg.provider);
        snprintf(meta.model, sizeof(meta.model), "%s", srv->coding_cfg.model);
        meta.sandbox = srv->sandbox;
        meta.approval = srv->approval;
        meta.message_count = srv->history ? (int)csilk_json_array_size(srv->history) : 0;
        meta.total_tokens = srv->last_prompt_tokens;
        meta.total_cost = 0.0;
        meta.updated_at = (int64_t)time(NULL);
        if (include_turns && srv->history) {
            hist = csilk_json_copy(srv->history);
        }
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (!is_current) {
        if (pico_cli_session_load(target, &meta, &hist) != 0) {
            csilk_json_free(hist);
            app_srv_send_error_with_id(srv, id_node, -32004, "thread not found");
            return;
        }
        if (!include_turns) {
            csilk_json_free(hist);
            hist = NULL;
        }
    }

    csilk_json_t* th = csilk_json_object();
    csilk_json_add_string(th, "id", meta.id);
    csilk_json_add_string(th, "title", meta.title);
    csilk_json_add_string(th, "workspace_root", meta.workspace_root);
    csilk_json_add_string(th, "provider", meta.provider);
    csilk_json_add_string(th, "model", meta.model);
    csilk_json_add_string(th, "sandbox_mode", ai_sandbox_mode_to_string(meta.sandbox));
    csilk_json_add_string(th, "approval_policy", ai_approval_policy_to_string(meta.approval));
    csilk_json_add_int(th, "message_count", meta.message_count);
    csilk_json_add_int(th, "total_tokens", meta.total_tokens);
    csilk_json_add_number(th, "total_cost", meta.total_cost);
    csilk_json_add_number(th, "updated_at", (double)meta.updated_at);
    if (include_turns) {
        csilk_json_add_array(th, "turns", hist ? hist : csilk_json_array());
    } else {
        csilk_json_free(hist);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "thread", th);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_session_delete(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "session_id") : NULL;
    if (!sid || !sid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "session_id is required");
        return;
    }
    if (pico_cli_session_delete(sid) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, "session not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "id", sid);
    app_srv_send_result_with_id(srv, id_node, res);
}
