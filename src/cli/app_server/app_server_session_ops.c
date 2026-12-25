#include "cli/app_server/app_server_priv.h"
#include "cli/session/coding_session.h"

#include "services/ai/coding/compact/coding_compact.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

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

static void
snapshot_rewound_session_locked(app_server_t* srv, pico_cli_session_meta_t* out_meta, csilk_json_t** out_hist)
{
    memset(out_meta, 0, sizeof(*out_meta));
    snprintf(out_meta->id, sizeof(out_meta->id), "%s", srv->session_id);
    snprintf(out_meta->title, sizeof(out_meta->title), "%s", srv->session_title);
    snprintf(out_meta->workspace_root, sizeof(out_meta->workspace_root), "%s", srv->workspace_root);
    snprintf(out_meta->provider, sizeof(out_meta->provider), "%s", srv->coding_cfg.provider);
    snprintf(out_meta->model, sizeof(out_meta->model), "%s", srv->coding_cfg.model);
    snprintf(out_meta->reasoning_effort, sizeof(out_meta->reasoning_effort), "%s", srv->coding_cfg.reasoning_effort);
    out_meta->sandbox = srv->sandbox;
    out_meta->approval = srv->approval;
    out_meta->updated_at = (int64_t)time(NULL);
    out_meta->compact_count = srv->compact_count;
    out_meta->last_prompt_tokens = srv->last_prompt_tokens;
    *out_hist = srv->history ? csilk_json_copy(srv->history) : csilk_json_array();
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
    pico_cli_session_meta_t smeta;
    csilk_json_t*           hist_snap = NULL;
    if (restored > 0) {
        snapshot_rewound_session_locked(srv, &smeta, &hist_snap);
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (hist_snap) {
        (void)pico_cli_session_save(&smeta, hist_snap);
        csilk_json_free(hist_snap);
    }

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
    uint64_t      gen_snap = srv->session_gen;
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
    if (cres.compacted && hcopy && !srv->turn_running && srv->session_gen == gen_snap) {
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
    csilk_json_add_int(res, "message_count", (int64_t)mc);
    csilk_json_add_int(res, "messages_before", (int64_t)cres.messages_before);
    csilk_json_add_int(res, "messages_compacted", (int64_t)cres.messages_compacted);
    csilk_json_add_int(res, "tokens_before", (int64_t)cres.tokens_before);
    csilk_json_add_int(res, "tokens_after", (int64_t)cres.tokens_after);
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
    pico_cli_session_meta_t smeta;
    csilk_json_t*           hist_snap = NULL;
    if (cnt > 0) {
        snapshot_rewound_session_locked(srv, &smeta, &hist_snap);
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (hist_snap) {
        (void)pico_cli_session_save(&smeta, hist_snap);
        csilk_json_free(hist_snap);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_int(res, "restored", (int64_t)cnt);
    csilk_json_add_string(res, "summary", summary);
    csilk_json_add_int(res, "message_count", (int64_t)mc);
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
    csilk_json_add_int(th, "updated_at", (int64_t)meta.updated_at);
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
