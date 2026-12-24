#include "services/ai/coding/lsp/coding_lsp_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static csilk_json_t*
make_td_pos_params(const char* uri, int line_0, int col_0)
{
    csilk_json_t* p = csilk_json_object();
    csilk_json_t* td = csilk_json_object();
    csilk_json_add_string(td, "uri", uri);
    csilk_json_add_object(p, "textDocument", td);
    csilk_json_t* pos = csilk_json_object();
    csilk_json_add_int(pos, "line", line_0);
    csilk_json_add_int(pos, "character", col_0);
    csilk_json_add_object(p, "position", pos);
    return p;
}

static csilk_json_t*
collect_cached_diags(coding_lsp_client_t* c, const char* ws_root, const char* uri_or_null,
                     int max_items, uint64_t* out_seq)
{
    csilk_json_t* out = csilk_json_array();
    pthread_mutex_lock(&c->state_mu);
    if (out_seq) *out_seq = c->diag_seq;
    for (size_t i = 0; i < c->diag_count && (int)csilk_json_array_size(out) < max_items; i++) {
        if (uri_or_null && strcmp(c->diags[i].uri, uri_or_null) != 0) continue;
        csilk_json_t* parsed = c->diags[i].diagnostics_json ? csilk_json_parse(c->diags[i].diagnostics_json) : NULL;
        if (!parsed) continue;
        csilk_json_t* norm = coding_lsp_format_diagnostics_arr(
            ws_root, c->diags[i].uri, parsed, max_items - (int)csilk_json_array_size(out));
        csilk_json_free(parsed);
        size_t n = csilk_json_array_size(norm);
        for (size_t j = 0; j < n; j++) {
            csilk_json_array_append(out, csilk_json_copy(csilk_json_array_get(norm, j)));
        }
        csilk_json_free(norm);
    }
    pthread_mutex_unlock(&c->state_mu);
    return out;
}

static csilk_json_t*
fetch_diagnostics_after(coding_lsp_client_t* c, const char* ws_root, const char* uri,
                        uint64_t prev_seq, int wait_ms, int timeout_ms, int max_items,
                        const volatile bool* cancel)
{
    if (c->cap_pull_diagnostics && uri && uri[0]) {
        csilk_json_t* p = csilk_json_object();
        csilk_json_t* td = csilk_json_object();
        csilk_json_add_string(td, "uri", uri);
        csilk_json_add_object(p, "textDocument", td);
        csilk_json_t* resp = coding_lsp_client_request(
            c, "textDocument/diagnostic", p, timeout_ms, cancel, NULL, 0);
        if (resp) {
            const csilk_json_t* res = csilk_json_get(resp, "result");
            const csilk_json_t* items = res ? csilk_json_get_array(res, "items") : NULL;
            if (items) {
                csilk_json_t* norm = coding_lsp_format_diagnostics_arr(ws_root, uri, items, max_items);
                csilk_json_free(resp);
                return norm;
            }
            csilk_json_free(resp);
        }
    }
    if (wait_ms > 0 && c->reader_running) {
        int64_t deadline = coding_lsp_now_ms() + wait_ms;
        int64_t settle_deadline = 0;
        pthread_mutex_lock(&c->state_mu);
        while (!c->dead) {
            if (cancel && *cancel) break;
            if (c->diag_seq > prev_seq && settle_deadline == 0) {
                settle_deadline = coding_lsp_now_ms() + 25;
                if (settle_deadline < deadline) deadline = settle_deadline;
            }
            int64_t rem = deadline - coding_lsp_now_ms();
            if (rem <= 0) break;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            int slice_ms = rem > 25 ? 25 : (int)rem;
            ts.tv_nsec += (long)slice_ms * 1000000L;
            while (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            (void)pthread_cond_timedwait(&c->diag_cv, &c->state_mu, &ts);
        }
        pthread_mutex_unlock(&c->state_mu);
    } else if (wait_ms > 0) {
        int64_t deadline = coding_lsp_now_ms() + wait_ms;
        int64_t settle_deadline = 0;
        while (coding_lsp_now_ms() < deadline) {
            if (cancel && *cancel) break;
            pthread_mutex_lock(&c->state_mu);
            uint64_t cur = c->diag_seq;
            pthread_mutex_unlock(&c->state_mu);
            if (cur > prev_seq && settle_deadline == 0) {
                /* Wait briefly to coalesce back-to-back didChange+didSave notifications. */
                settle_deadline = coding_lsp_now_ms() + 25;
                if (settle_deadline < deadline) deadline = settle_deadline;
            }
            /* Pump any queued server notification when running synchronously */
            pthread_mutex_lock(&c->mu);
            int64_t slice = coding_lsp_now_ms() + 20;
            if (slice > deadline) slice = deadline;
            csilk_json_t* msg = coding_lsp_read_json(c, slice, cancel, NULL, 0);
            if (msg) {
                coding_lsp_client_handle_server_message(c, msg, deadline);
                csilk_json_free(msg);
            }
            pthread_mutex_unlock(&c->mu);
        }
    }
    return collect_cached_diags(c, ws_root, uri, max_items, NULL);
}

static csilk_json_t*
base_ok(const coding_lsp_client_t* c, const char* action, const char* lang)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_bool(o, "available", true);
    csilk_json_add_string(o, "action", action);
    csilk_json_add_string(o, "language", lang);
    csilk_json_add_string(o, "server", c->server_name);
    if (c->indexing) csilk_json_add_bool(o, "indexing", true);
    return o;
}

static csilk_json_t*
check_rpc_error(const csilk_json_t* resp, const char* action, const char* lang)
{
    const csilk_json_t* e = csilk_json_get(resp, "error");
    if (!e) return NULL;
    const char* msg = csilk_json_is_object(e) ? csilk_json_get_string(e, "message") : NULL;
    char buf[256];
    snprintf(buf, sizeof(buf), "lsp error: %s", (msg && msg[0]) ? msg : "unknown error");
    return coding_lsp_unavailable(action, lang, buf);
}

static csilk_json_t*
exec_location_action(coding_lsp_client_t* c, const coding_lsp_query_req_t* req,
                     const char* ws_real, const char* lang, const char* uri, int timeout_ms)
{
    const char* method = strcmp(req->action, "declaration") == 0 ? "textDocument/declaration"
                       : strcmp(req->action, "implementation") == 0 ? "textDocument/implementation"
                       : "textDocument/definition";
    int col_0 = 0;
    (void)coding_lsp_resolve_utf16_col(req->resolved_path, req->line, req->column, req->symbol, &col_0);
    char err[256] = {0};
    csilk_json_t* resp = coding_lsp_client_request(
        c, method, make_td_pos_params(uri, req->line - 1, col_0), timeout_ms, req->cancel_token, err, sizeof(err));
    if (!resp) return coding_lsp_unavailable(req->action, lang, err[0] ? err : "lsp request failed");
    csilk_json_t* rerr = check_rpc_error(resp, req->action, lang);
    if (rerr) { csilk_json_free(resp); return rerr; }
    csilk_json_t* locs = coding_lsp_format_locations(ws_real, csilk_json_get(resp, "result"), true);
    csilk_json_free(resp);
    csilk_json_t* o = base_ok(c, req->action, lang);
    csilk_json_add_int(o, "count", (int64_t)csilk_json_array_size(locs));
    csilk_json_add_array(o, "locations", locs);
    return o;
}

static csilk_json_t*
exec_references(coding_lsp_client_t* c, const coding_lsp_query_req_t* req,
                const char* ws_real, const char* lang, const char* uri, int timeout_ms)
{
    int col_0 = 0;
    (void)coding_lsp_resolve_utf16_col(req->resolved_path, req->line, req->column, req->symbol, &col_0);
    csilk_json_t* p = make_td_pos_params(uri, req->line - 1, col_0);
    csilk_json_t* rctx = csilk_json_object();
    csilk_json_add_bool(rctx, "includeDeclaration", true);
    csilk_json_add_object(p, "context", rctx);
    char err[256] = {0};
    csilk_json_t* resp = coding_lsp_client_request(
        c, "textDocument/references", p, timeout_ms, req->cancel_token, err, sizeof(err));
    if (!resp) return coding_lsp_unavailable(req->action, lang, err[0] ? err : "lsp request failed");
    csilk_json_t* rerr = check_rpc_error(resp, req->action, lang);
    if (rerr) { csilk_json_free(resp); return rerr; }
    bool truncated = false;
    int total = 0;
    char spill[256] = {0};
    csilk_json_t* refs = coding_lsp_format_references(
        ws_real, csilk_json_get(resp, "result"), req->offset, req->max_results,
        &truncated, &total, spill, sizeof(spill));
    csilk_json_free(resp);
    csilk_json_t* o = base_ok(c, req->action, lang);
    csilk_json_add_int(o, "total", total);
    csilk_json_add_bool(o, "truncated", truncated);
    csilk_json_add_array(o, "references", refs);
    if (truncated && spill[0]) {
        csilk_json_add_string(o, "spill_path", spill);
        csilk_json_add_string(o, "hint", "Full references saved to spill_path; inspect with read_file.");
    }
    return o;
}

static csilk_json_t*
exec_hover(coding_lsp_client_t* c, const coding_lsp_query_req_t* req,
           const char* lang, const char* uri, int timeout_ms)
{
    int col_0 = 0;
    (void)coding_lsp_resolve_utf16_col(req->resolved_path, req->line, req->column, req->symbol, &col_0);
    char err[256] = {0};
    csilk_json_t* resp = coding_lsp_client_request(
        c, "textDocument/hover", make_td_pos_params(uri, req->line - 1, col_0),
        timeout_ms, req->cancel_token, err, sizeof(err));
    if (!resp) return coding_lsp_unavailable(req->action, lang, err[0] ? err : "lsp request failed");
    csilk_json_t* rerr = check_rpc_error(resp, req->action, lang);
    if (rerr) { csilk_json_free(resp); return rerr; }
    char* text = coding_lsp_extract_hover_text(csilk_json_get(resp, "result"));
    csilk_json_free(resp);
    csilk_json_t* o = base_ok(c, req->action, lang);
    csilk_json_add_string(o, "hover", text ? text : "");
    free(text);
    return o;
}

static csilk_json_t*
exec_call_hierarchy(coding_lsp_client_t* c, const coding_lsp_query_req_t* req,
                    const char* ws_real, const char* lang, const char* uri, int timeout_ms)
{
    bool outgoing = (req->direction && strcmp(req->direction, "outgoing") == 0);
    int col_0 = 0;
    (void)coding_lsp_resolve_utf16_col(req->resolved_path, req->line, req->column, req->symbol, &col_0);
    char err[256] = {0};
    csilk_json_t* prep = coding_lsp_client_request(
        c, "textDocument/prepareCallHierarchy", make_td_pos_params(uri, req->line - 1, col_0),
        timeout_ms, req->cancel_token, err, sizeof(err));
    if (!prep) return coding_lsp_unavailable(req->action, lang, err[0] ? err : "call hierarchy failed");
    csilk_json_t* perr = check_rpc_error(prep, req->action, lang);
    if (perr) { csilk_json_free(prep); return perr; }
    const csilk_json_t* items = csilk_json_get_array(prep, "result");
    if (!items || csilk_json_array_size(items) == 0) {
        csilk_json_free(prep);
        csilk_json_t* o = base_ok(c, req->action, lang);
        csilk_json_add_string(o, "direction", outgoing ? "outgoing" : "incoming");
        csilk_json_add_array(o, "items", csilk_json_array());
        return o;
    }
    csilk_json_t* cp = csilk_json_object();
    csilk_json_add_object(cp, "item", csilk_json_copy(csilk_json_array_get(items, 0)));
    csilk_json_free(prep);
    const char* method = outgoing ? "callHierarchy/outgoingCalls" : "callHierarchy/incomingCalls";
    csilk_json_t* resp = coding_lsp_client_request(c, method, cp, timeout_ms, req->cancel_token, err, sizeof(err));
    if (!resp) return coding_lsp_unavailable(req->action, lang, err[0] ? err : "call hierarchy failed");
    csilk_json_t* rerr = check_rpc_error(resp, req->action, lang);
    if (rerr) { csilk_json_free(resp); return rerr; }
    csilk_json_t* formatted = coding_lsp_format_call_hierarchy(
        ws_real, csilk_json_get(resp, "result"), outgoing, req->max_results);
    csilk_json_free(resp);
    csilk_json_t* o = base_ok(c, req->action, lang);
    csilk_json_add_string(o, "direction", outgoing ? "outgoing" : "incoming");
    csilk_json_add_int(o, "count", (int64_t)csilk_json_array_size(formatted));
    csilk_json_add_array(o, "items", formatted);
    return o;
}

static csilk_json_t*
exec_symbols(coding_lsp_client_t* c, const coding_lsp_query_req_t* req,
             const char* ws_real, const char* lang, const char* uri, int timeout_ms)
{
    char err[256] = {0};
    if (uri && uri[0]) {
        csilk_json_t* p = csilk_json_object();
        csilk_json_t* td = csilk_json_object();
        csilk_json_add_string(td, "uri", uri);
        csilk_json_add_object(p, "textDocument", td);
        csilk_json_t* resp = coding_lsp_client_request(
            c, "textDocument/documentSymbol", p, timeout_ms, req->cancel_token, err, sizeof(err));
        if (!resp) return coding_lsp_unavailable(req->action, lang, err[0] ? err : "documentSymbol failed");
        csilk_json_t* rerr = check_rpc_error(resp, req->action, lang);
        if (rerr) { csilk_json_free(resp); return rerr; }
        csilk_json_t* out = csilk_json_array();
        bool truncated = false;
        coding_lsp_flatten_doc_symbols(csilk_json_get(resp, "result"), req->max_results, out, &truncated);
        csilk_json_free(resp);
        csilk_json_t* o = base_ok(c, req->action, lang);
        csilk_json_add_int(o, "count", (int64_t)csilk_json_array_size(out));
        csilk_json_add_bool(o, "truncated", truncated);
        csilk_json_add_array(o, "symbols", out);
        return o;
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_add_string(p, "query", req->query ? req->query : "");
    csilk_json_t* resp = coding_lsp_client_request(
        c, "workspace/symbol", p, timeout_ms, req->cancel_token, err, sizeof(err));
    if (!resp) return coding_lsp_unavailable(req->action, lang, err[0] ? err : "workspace/symbol failed");
    csilk_json_t* rerr = check_rpc_error(resp, req->action, lang);
    if (rerr) { csilk_json_free(resp); return rerr; }
    bool truncated = false;
    int total = 0;
    csilk_json_t* out = coding_lsp_format_ws_symbols(
        ws_real, csilk_json_get(resp, "result"), req->offset, req->max_results, &truncated, &total);
    csilk_json_free(resp);
    csilk_json_t* o = base_ok(c, req->action, lang);
    csilk_json_add_int(o, "total", total);
    csilk_json_add_bool(o, "truncated", truncated);
    csilk_json_add_array(o, "symbols", out);
    return o;
}

csilk_json_t*
coding_lsp_query(const coding_lsp_query_req_t* req)
{
    if (!req || !req->action || !req->action[0]) return coding_lsp_unavailable("", "", "missing action");
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);
    if (!cfg.enabled) return coding_lsp_unavailable(req->action, req->language, "lsp disabled by config");

    char ws_real[PATH_MAX];
    const char* raw_ws = (req->workspace_root && req->workspace_root[0]) ? req->workspace_root : ".";
    if (!realpath(raw_ws, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", raw_ws);

    char lang[32] = {0}, key[32] = {0};
    if (req->resolved_path && req->resolved_path[0]) {
        if (!coding_lsp_lang_for_path(req->resolved_path, lang, sizeof(lang), key, sizeof(key))) {
            return coding_lsp_unavailable(req->action, "", "unsupported file extension");
        }
    } else if (req->language && req->language[0]) {
        coding_lsp_server_key_for_lang(req->language, lang, sizeof(lang), key, sizeof(key));
    } else {
        return coding_lsp_unavailable(req->action, "", "path or language is required");
    }

    char eff_root[PATH_MAX];
    coding_lsp_effective_root(ws_real, req->resolved_path, key, eff_root, sizeof(eff_root));
    coding_lsp_resolved_server_t spec;
    char reason[256] = {0};
    if (coding_lsp_resolve_server(eff_root, lang, key, &cfg, &spec, reason, sizeof(reason)) != 0) {
        return coding_lsp_unavailable(req->action, lang, reason);
    }
    coding_lsp_client_t* c = coding_lsp_pool_acquire(
        eff_root, &spec, req->sandbox_mode, true, req->cancel_token, reason, sizeof(reason));
    if (!c) return coding_lsp_unavailable(req->action, lang, reason[0] ? reason : "failed to start lsp");

    char uri[PATH_MAX + 32] = {0};
    uint64_t prev_seq = 0;
    pthread_mutex_lock(&c->state_mu);
    prev_seq = c->diag_seq;
    pthread_mutex_unlock(&c->state_mu);
    if (req->resolved_path && req->resolved_path[0]) {
        if (coding_lsp_client_sync_doc(c, req->resolved_path, lang, false, false,
                                       cfg.timeout_ms, req->cancel_token,
                                       uri, sizeof(uri), reason, sizeof(reason)) != 0) {
            coding_lsp_pool_release(c);
            return coding_lsp_unavailable(req->action, lang, reason[0] ? reason : "sync doc failed");
        }
    }

    coding_lsp_query_req_t q = *req;
    if (q.max_results <= 0) q.max_results = 50;
    if (q.max_results > 200) q.max_results = 200;

    csilk_json_t* res = NULL;
    if (strcmp(q.action, "definition") == 0 || strcmp(q.action, "declaration") == 0 ||
        strcmp(q.action, "implementation") == 0) {
        res = exec_location_action(c, &q, ws_real, lang, uri, cfg.timeout_ms);
    } else if (strcmp(q.action, "references") == 0) {
        res = exec_references(c, &q, ws_real, lang, uri, cfg.timeout_ms);
    } else if (strcmp(q.action, "hover") == 0) {
        res = exec_hover(c, &q, lang, uri, cfg.timeout_ms);
    } else if (strcmp(q.action, "call_hierarchy") == 0) {
        res = exec_call_hierarchy(c, &q, ws_real, lang, uri, cfg.timeout_ms);
    } else if (strcmp(q.action, "symbols") == 0) {
        res = exec_symbols(c, &q, ws_real, lang, uri, cfg.timeout_ms);
    } else if (strcmp(q.action, "diagnostics") == 0) {
        csilk_json_t* diags = uri[0]
            ? fetch_diagnostics_after(c, ws_real, uri, prev_seq, 250, cfg.timeout_ms, q.max_results, q.cancel_token)
            : collect_cached_diags(c, ws_real, NULL, q.max_results, NULL);
        res = base_ok(c, q.action, lang);
        csilk_json_add_int(res, "count", (int64_t)csilk_json_array_size(diags));
        csilk_json_add_array(res, "diagnostics", diags);
    } else {
        res = coding_lsp_unavailable(q.action, lang, "unknown lsp action");
    }
    if (c->dead) coding_lsp_pool_discard(c);
    else coding_lsp_pool_release(c);
    return res;
}

csilk_json_t*
coding_lsp_notify_file_saved(const char* workspace_root, const char* resolved_path,
                             bool collect_diagnostics, int wait_ms, const volatile bool* cancel_token)
{
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);
    if (!cfg.enabled || !cfg.auto_diagnostics_on_patch || !workspace_root || !resolved_path) return NULL;
    char ws_real[PATH_MAX];
    if (!realpath(workspace_root, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", workspace_root);
    char lang[32] = {0}, key[32] = {0};
    if (!coding_lsp_lang_for_path(resolved_path, lang, sizeof(lang), key, sizeof(key))) return NULL;
    char eff_root[PATH_MAX];
    coding_lsp_effective_root(ws_real, resolved_path, key, eff_root, sizeof(eff_root));
    coding_lsp_resolved_server_t spec = {0};
    snprintf(spec.language_id, sizeof(spec.language_id), "%s", lang);
    snprintf(spec.server_key, sizeof(spec.server_key), "%s", key);
    coding_lsp_client_t* c = coding_lsp_pool_acquire(
        eff_root, &spec, AI_SANDBOX_READ_ONLY, false, cancel_token, NULL, 0);
    if (!c) return NULL;
    uint64_t prev_seq = 0;
    pthread_mutex_lock(&c->state_mu);
    prev_seq = c->diag_seq;
    pthread_mutex_unlock(&c->state_mu);
    char uri[PATH_MAX + 32] = {0};
    if (coding_lsp_client_sync_doc(c, resolved_path, lang, true, true,
                                   cfg.timeout_ms, cancel_token, uri, sizeof(uri), NULL, 0) != 0) {
        coding_lsp_pool_release(c);
        return NULL;
    }
    csilk_json_t* diags = collect_diagnostics
        ? fetch_diagnostics_after(c, ws_real, uri, prev_seq, wait_ms > 0 ? wait_ms : 250, cfg.timeout_ms, 20, cancel_token)
        : NULL;
    if (c->dead) coding_lsp_pool_discard(c);
    else coding_lsp_pool_release(c);
    return diags;
}

int
coding_lsp_document_symbols_if_active(const char* workspace_root, const char* resolved_path,
                                      int max_symbols, const volatile bool* cancel_token,
                                      csilk_json_t** out_symbols, int* out_total_lines,
                                      bool* out_truncated)
{
    if (!workspace_root || !resolved_path || !out_symbols) return -1;
    if (!coding_lsp_is_enabled()) return -1;
    char ws_real[PATH_MAX];
    if (!realpath(workspace_root, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", workspace_root);
    char lang[32] = {0}, key[32] = {0};
    if (!coding_lsp_lang_for_path(resolved_path, lang, sizeof(lang), key, sizeof(key))) return -1;
    char eff_root[PATH_MAX];
    coding_lsp_effective_root(ws_real, resolved_path, key, eff_root, sizeof(eff_root));
    coding_lsp_resolved_server_t spec = {0};
    snprintf(spec.language_id, sizeof(spec.language_id), "%s", lang);
    snprintf(spec.server_key, sizeof(spec.server_key), "%s", key);
    coding_lsp_client_t* c = coding_lsp_pool_acquire(
        eff_root, &spec, AI_SANDBOX_READ_ONLY, false, cancel_token, NULL, 0);
    if (!c || !c->cap_doc_symbol) {
        if (c) coding_lsp_pool_release(c);
        return -1;
    }
    coding_lsp_runtime_cfg_t cfg;
    coding_lsp_get_runtime_config(&cfg);
    char uri[PATH_MAX + 32] = {0};
    if (coding_lsp_client_sync_doc(c, resolved_path, lang, false, false,
                                   cfg.timeout_ms, cancel_token, uri, sizeof(uri), NULL, 0) != 0) {
        coding_lsp_pool_release(c);
        return -1;
    }
    csilk_json_t* p = csilk_json_object();
    csilk_json_t* td = csilk_json_object();
    csilk_json_add_string(td, "uri", uri);
    csilk_json_add_object(p, "textDocument", td);
    csilk_json_t* resp = coding_lsp_client_request(
        c, "textDocument/documentSymbol", p, cfg.timeout_ms, cancel_token, NULL, 0);
    int dead = c->dead;
    if (dead) coding_lsp_pool_discard(c);
    else coding_lsp_pool_release(c);
    if (!resp) return -1;
    if (csilk_json_get(resp, "error") != NULL) { csilk_json_free(resp); return -1; }
    const csilk_json_t* result = csilk_json_get(resp, "result");
    if (!result || !csilk_json_is_array(result)) {
        csilk_json_free(resp);
        return -1;
    }
    csilk_json_t* out = csilk_json_array();
    bool trunc = false;
    coding_lsp_flatten_doc_symbols(result, max_symbols > 0 ? max_symbols : 120, out, &trunc);
    csilk_json_free(resp);
    *out_symbols = out;
    if (out_total_lines) *out_total_lines = coding_lsp_count_file_lines(resolved_path);
    if (out_truncated) *out_truncated = trunc;
    return 0;
}
