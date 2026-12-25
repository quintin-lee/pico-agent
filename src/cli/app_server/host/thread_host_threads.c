#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/app_server_thread_ext_priv.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/worktree/coding_worktree.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

typedef struct {
    char    thread_id[64];
    char    project_id[64];
    char    cwd[PATH_MAX];
    char    worktree_path[PATH_MAX];
    char    title[128];
    char    preview[256];
    char    git_branch[128];
    char    git_commit[48];
    char    forked_from[64];
    char    provider[64];
    char    model[128];
    char    section_id[64];
    bool    has_section_id;
    bool    pinned;
    bool    archived;
    int64_t created_at;
    int64_t updated_at;
    int64_t last_viewed_at;
    int     sort_order;
    int     message_count;
    int     total_tokens;
    bool    has_sandbox;
    ai_sandbox_mode_t sandbox;
    bool    has_approval;
    ai_approval_policy_t approval;
    const char* runtime;
} thread_row_t;

static int
cmp_thread_rows(const void* a, const void* b)
{
    const thread_row_t* ra = (const thread_row_t*)a;
    const thread_row_t* rb = (const thread_row_t*)b;
    if (ra->pinned != rb->pinned) {
        return ra->pinned ? -1 : 1;
    }
    if (ra->has_section_id && rb->has_section_id &&
        strcmp(ra->section_id, rb->section_id) == 0 &&
        ra->sort_order != rb->sort_order) {
        return (ra->sort_order < rb->sort_order) ? -1 : 1;
    }
    if (ra->updated_at != rb->updated_at) {
        return (rb->updated_at > ra->updated_at) ? 1 : -1;
    }
    return strcmp(rb->thread_id, ra->thread_id);
}

void
th_emit_thread_updated(thread_host_t* h, const char* thread_id, csilk_json_t* patch)
{
    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_string(notif, "threadId", thread_id);
    csilk_json_add_object(notif, "patch", patch ? patch : csilk_json_object());
    th_send_notification(h, "thread/updated", notif);
}

csilk_json_t*
th_build_thread_json(thread_host_t*            h,
                     const th_session_cache_t* sc,
                     const th_entry_t*         e,
                     const char*               proj_id,
                     const char*               runtime)
{
    (void)h;
    csilk_json_t* o = csilk_json_object();
    csilk_json_t* ref = csilk_json_object();
    csilk_json_add_string(ref, "connectionId", "local");
    csilk_json_add_string(ref, "threadId", sc->thread_id);
    csilk_json_add_object(o, "ref", ref);
    csilk_json_add_string(o, "projectId", proj_id ? proj_id : "");
    if (sc->workspace_root[0]) {
        csilk_json_add_string(o, "cwd", sc->workspace_root);
        th_project_t* p = proj_id && proj_id[0] ? th_find_project_by_id_locked(h, proj_id) : NULL;
        if (p && strcmp(p->path, sc->workspace_root) != 0) {
            csilk_json_add_string(o, "worktreePath", sc->workspace_root);
        }
    }
    csilk_json_add_string(o, "title", sc->title[0] ? sc->title : "New thread");
    if (sc->preview[0]) csilk_json_add_string(o, "preview", sc->preview);
    csilk_json_add_int(o, "createdAt", sc->created_at > 0 ? sc->created_at : sc->updated_at);
    csilk_json_add_int(o, "updatedAt", sc->updated_at);
    if (sc->git_branch[0]) csilk_json_add_string(o, "gitBranch", sc->git_branch);
    if (sc->git_commit[0]) csilk_json_add_string(o, "gitCommit", sc->git_commit);
    if (sc->forked_from[0]) csilk_json_add_string(o, "forkedFrom", sc->forked_from);
    if (sc->model[0]) csilk_json_add_string(o, "model", sc->model);
    if (sc->provider[0]) csilk_json_add_string(o, "provider", sc->provider);
    if (e && e->has_sandbox) csilk_json_add_string(o, "sandboxMode", ai_sandbox_mode_to_string(e->sandbox));
    if (e && e->has_approval) csilk_json_add_string(o, "approvalPolicy", ai_approval_policy_to_string(e->approval));
    csilk_json_add_bool(o, "pinned", e ? e->pinned : false);
    const char* sec = (e && e->has_section_id && e->section_id[0]) ? e->section_id : (sc->ext_section_id[0] ? sc->ext_section_id : NULL);
    if (sec) csilk_json_add_string(o, "sectionId", sec); else csilk_json_add_null(o, "sectionId");
    csilk_json_add_bool(o, "archived", e ? e->archived : false);
    if (e && e->last_viewed_at > 0) csilk_json_add_int(o, "lastViewedAt", e->last_viewed_at);
    csilk_json_add_string(o, "runtime", runtime ? runtime : "idle");
    csilk_json_add_int(o, "messageCount", sc->message_count);
    csilk_json_add_int(o, "totalTokens", sc->total_tokens);
    return o;
}

static const char*
worker_runtime_locked(thread_host_t* h, const char* thread_id)
{
    for (th_worker_t* w = h->workers; w; w = w->next) {
        if (strcmp(w->thread_id, thread_id) == 0) {
            pthread_mutex_lock(&w->state_lock);
            const char* rt = th_runtime_name(w->state, w->last_turn_error);
            pthread_mutex_unlock(&w->state_lock);
            return rt;
        }
    }
    return "idle";
}

static bool
contains_ci(const char* hay, const char* needle)
{
    return (hay && hay[0] && needle && needle[0] && strcasestr(hay, needle) != NULL);
}

void
th_handle_thread_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* cid = params ? csilk_json_get_string(params, "connectionId") : NULL;
    if (cid && cid[0] && strcmp(cid, "local") != 0) {
        th_send_error(h, id_node, -32602, "host only serves local connection");
        return;
    }
    const char* proj_filter = params ? csilk_json_get_string(params, "projectId") : NULL;
    const char* cwd_filter = params ? csilk_json_get_string(params, "cwd") : NULL;
    const char* search = params ? csilk_json_get_string(params, "searchTerm") : NULL;
    const char* sec_filter = params ? csilk_json_get_string(params, "sectionId") : NULL;
    const char* cursor = params ? csilk_json_get_string(params, "cursor") : NULL;
    bool want_archived = params ? csilk_json_as_bool(csilk_json_get(params, "archived"), false) : false;
    const csilk_json_t* pin_node = params ? csilk_json_get(params, "pinned") : NULL;
    bool has_pin_filter = (pin_node != NULL && !csilk_json_is_null(pin_node));
    bool want_pinned = has_pin_filter ? csilk_json_as_bool(pin_node, false) : false;
    int limit = params ? (int)csilk_json_as_int64(csilk_json_get(params, "limit"), 200) : 200;
    if (limit <= 0 || limit > 500) limit = 200;

    char canon_cwd[PATH_MAX] = {0};
    if (cwd_filter && cwd_filter[0]) {
        if (!realpath(cwd_filter, canon_cwd)) {
            snprintf(canon_cwd, sizeof(canon_cwd), "%s", cwd_filter);
        }
    }

    pthread_mutex_lock(&h->lock);
    th_refresh_session_cache_locked(h, false);
    thread_row_t* rows = h->cache_count ? (thread_row_t*)calloc(h->cache_count, sizeof(*rows)) : NULL;
    size_t rcnt = 0;

    for (size_t i = 0; i < h->cache_count && rows; i++) {
        const th_session_cache_t* sc = &h->cache[i];
        th_project_t* p = th_find_project_for_cwd_locked(h, sc->workspace_root);
        if (!p) {
            continue; /* unregistered projects are hidden (also from search) */
        }
        if (proj_filter && proj_filter[0] && strcmp(p->id, proj_filter) != 0) continue;
        if (canon_cwd[0] && strcmp(sc->workspace_root, canon_cwd) != 0 && strcmp(p->path, canon_cwd) != 0) continue;

        const th_entry_t* e = th_find_entry_locked(h, sc->thread_id);
        bool arch = e ? e->archived : false;
        if (arch != want_archived) continue;
        bool pin = e ? e->pinned : false;
        if (has_pin_filter && pin != want_pinned) continue;
        const char* sid = (e && e->has_section_id && e->section_id[0]) ? e->section_id : sc->ext_section_id;
        if (sec_filter && sec_filter[0] && strcmp(sid, sec_filter) != 0) continue;

        if (search && search[0]) {
            bool match = contains_ci(sc->title, search) ||
                         contains_ci(sc->thread_id, search) ||
                         contains_ci(sc->git_branch, search) ||
                         contains_ci(p->name, search) ||
                         contains_ci(p->path, search);
            if (!match) continue;
        }
        thread_row_t* r = &rows[rcnt++];
        snprintf(r->thread_id, sizeof(r->thread_id), "%s", sc->thread_id);
        snprintf(r->project_id, sizeof(r->project_id), "%s", p->id);
        snprintf(r->cwd, sizeof(r->cwd), "%s", sc->workspace_root);
        if (strcmp(p->path, sc->workspace_root) != 0) {
            snprintf(r->worktree_path, sizeof(r->worktree_path), "%s", sc->workspace_root);
        }
        snprintf(r->title, sizeof(r->title), "%s", sc->title[0] ? sc->title : "New thread");
        snprintf(r->preview, sizeof(r->preview), "%s", sc->preview);
        snprintf(r->git_branch, sizeof(r->git_branch), "%s", sc->git_branch);
        snprintf(r->git_commit, sizeof(r->git_commit), "%s", sc->git_commit);
        snprintf(r->forked_from, sizeof(r->forked_from), "%s", sc->forked_from);
        snprintf(r->provider, sizeof(r->provider), "%s", sc->provider);
        snprintf(r->model, sizeof(r->model), "%s", sc->model);
        if (sid && sid[0]) {
            r->has_section_id = true;
            snprintf(r->section_id, sizeof(r->section_id), "%s", sid);
        }
        r->pinned = pin;
        r->archived = arch;
        r->created_at = sc->created_at > 0 ? sc->created_at : sc->updated_at;
        r->updated_at = sc->updated_at;
        r->last_viewed_at = e ? e->last_viewed_at : 0;
        r->sort_order = e ? e->sort_order : 0;
        r->message_count = sc->message_count;
        r->total_tokens = sc->total_tokens;
        r->has_sandbox = e ? e->has_sandbox : false;
        r->sandbox = e ? e->sandbox : AI_SANDBOX_WORKSPACE_WRITE;
        r->has_approval = e ? e->has_approval : false;
        r->approval = e ? e->approval : AI_APPROVAL_ON_REQUEST;
        r->runtime = worker_runtime_locked(h, sc->thread_id);
    }
    pthread_mutex_unlock(&h->lock);

    if (rows && rcnt > 1) {
        qsort(rows, rcnt, sizeof(*rows), cmp_thread_rows);
    }
    /* Opaque keyset cursor: "<pinned>:<updatedAt>:<threadId>" */
    size_t start = 0;
    if (cursor && cursor[0]) {
        int cp = 0;
        long long cts = 0;
        char cid_tid[64] = {0};
        if (sscanf(cursor, "%d:%lld:%63s", &cp, &cts, cid_tid) == 3) {
            for (size_t i = 0; i < rcnt; i++) {
                if ((rows[i].pinned ? 1 : 0) == cp && rows[i].updated_at == (int64_t)cts &&
                    strcmp(rows[i].thread_id, cid_tid) == 0) {
                    start = i + 1;
                    break;
                }
            }
        }
    }
    csilk_json_t* data = csilk_json_array();
    size_t end = start + (size_t)limit;
    if (end > rcnt) end = rcnt;
    for (size_t i = start; i < end; i++) {
        thread_row_t* r = &rows[i];
        csilk_json_t* o = csilk_json_object();
        csilk_json_t* ref = csilk_json_object();
        csilk_json_add_string(ref, "connectionId", "local");
        csilk_json_add_string(ref, "threadId", r->thread_id);
        csilk_json_add_object(o, "ref", ref);
        csilk_json_add_string(o, "projectId", r->project_id);
        if (r->cwd[0]) csilk_json_add_string(o, "cwd", r->cwd);
        if (r->worktree_path[0]) csilk_json_add_string(o, "worktreePath", r->worktree_path);
        csilk_json_add_string(o, "title", r->title);
        if (r->preview[0]) csilk_json_add_string(o, "preview", r->preview);
        csilk_json_add_int(o, "createdAt", r->created_at);
        csilk_json_add_int(o, "updatedAt", r->updated_at);
        if (r->git_branch[0]) csilk_json_add_string(o, "gitBranch", r->git_branch);
        if (r->git_commit[0]) csilk_json_add_string(o, "gitCommit", r->git_commit);
        if (r->forked_from[0]) csilk_json_add_string(o, "forkedFrom", r->forked_from);
        if (r->model[0]) csilk_json_add_string(o, "model", r->model);
        if (r->provider[0]) csilk_json_add_string(o, "provider", r->provider);
        if (r->has_sandbox) csilk_json_add_string(o, "sandboxMode", ai_sandbox_mode_to_string(r->sandbox));
        if (r->has_approval) csilk_json_add_string(o, "approvalPolicy", ai_approval_policy_to_string(r->approval));
        csilk_json_add_bool(o, "pinned", r->pinned);
        if (r->has_section_id) csilk_json_add_string(o, "sectionId", r->section_id);
        else csilk_json_add_null(o, "sectionId");
        csilk_json_add_bool(o, "archived", r->archived);
        if (r->last_viewed_at > 0) csilk_json_add_int(o, "lastViewedAt", r->last_viewed_at);
        csilk_json_add_string(o, "runtime", r->runtime ? r->runtime : "idle");
        csilk_json_add_int(o, "messageCount", r->message_count);
        csilk_json_add_int(o, "totalTokens", r->total_tokens);
        csilk_json_array_append(data, o);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "data", data);
    if (end < rcnt && end > start) {
        char next_cur[128];
        thread_row_t* last = &rows[end - 1];
        snprintf(next_cur, sizeof(next_cur), "%d:%lld:%s",
                 last->pinned ? 1 : 0, (long long)last->updated_at, last->thread_id);
        csilk_json_add_string(res, "nextCursor", next_cur);
    } else {
        csilk_json_add_null(res, "nextCursor");
    }
    free(rows);
    th_send_result(h, id_node, res);
}

void
th_handle_thread_start(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* req_pid = params ? csilk_json_get_string(params, "projectId") : NULL;
    const char* req_cwd = params ? csilk_json_get_string(params, "cwd") : NULL;
    if ((!req_pid || !req_pid[0]) && (!req_cwd || !req_cwd[0])) {
        th_send_error(h, id_node, -32602, "projectId or cwd is required");
        return;
    }

    char proj_id[64] = {0};
    char proj_path[PATH_MAX] = {0};
    char session_cwd[PATH_MAX] = {0};
    bool proj_created = false;

    pthread_mutex_lock(&h->lock);
    if (req_pid && req_pid[0]) {
        th_project_t* p = th_find_project_by_id_locked(h, req_pid);
        if (!p) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32004, "project not found");
            return;
        }
        snprintf(proj_id, sizeof(proj_id), "%s", p->id);
        snprintf(proj_path, sizeof(proj_path), "%s", p->path);
        snprintf(session_cwd, sizeof(session_cwd), "%s", p->path);
        p->last_opened_at = (int64_t)time(NULL);
        if (req_cwd && req_cwd[0]) {
            char canon_req[PATH_MAX];
            struct stat st;
            if (!realpath(req_cwd, canon_req) || stat(canon_req, &st) != 0 || !S_ISDIR(st.st_mode)) {
                pthread_mutex_unlock(&h->lock);
                th_send_error(h, id_node, -32602, "cwd must be an existing directory");
                return;
            }
            if (strcmp(canon_req, proj_path) != 0) {
                th_project_t* owner = th_find_project_for_cwd_locked(h, canon_req);
                if (!owner || strcmp(owner->id, proj_id) != 0) {
                    pthread_mutex_unlock(&h->lock);
                    th_send_error(h, id_node, -32003, "cwd does not belong to project or verified worktree");
                    return;
                }
                snprintf(session_cwd, sizeof(session_cwd), "%s", canon_req);
            }
        }
    } else {
        struct stat st;
        if (!realpath(req_cwd, proj_path) || stat(proj_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32602, "cwd must be an existing directory");
            return;
        }
        snprintf(session_cwd, sizeof(session_cwd), "%s", proj_path);
        th_project_t* p = th_find_project_for_cwd_locked(h, proj_path);
        if (!p) {
            p = th_ensure_project_locked(h, proj_path, NULL, &proj_created);
        } else {
            snprintf(proj_path, sizeof(proj_path), "%s", p->path);
        }
        if (!p) {
            pthread_mutex_unlock(&h->lock);
            th_send_error(h, id_node, -32000, "out of memory");
            return;
        }
        p->last_opened_at = (int64_t)time(NULL);
        snprintf(proj_id, sizeof(proj_id), "%s", p->id);
        (void)th_catalog_save_projects(h);
    }
    pthread_mutex_unlock(&h->lock);

    const char* sb_s = params ? csilk_json_get_string(params, "sandboxMode") : NULL;
    const char* ap_s = params ? csilk_json_get_string(params, "approvalPolicy") : NULL;
    bool has_sb = (sb_s && sb_s[0]);
    bool has_ap = (ap_s && ap_s[0]);
    ai_sandbox_mode_t req_sb = AI_SANDBOX_WORKSPACE_WRITE;
    ai_approval_policy_t req_ap = AI_APPROVAL_ON_REQUEST;
    if (has_sb && !th_parse_sandbox_strict(sb_s, &req_sb)) {
        th_send_error(h, id_node, -32602, "invalid sandboxMode");
        return;
    }
    if (has_ap && !th_parse_approval_strict(ap_s, &req_ap)) {
        th_send_error(h, id_node, -32602, "invalid approvalPolicy");
        return;
    }
    ai_sandbox_mode_t eff_sb;
    ai_approval_policy_t eff_ap;
    bool clamped = false;
    th_resolve_effective_policy(h, proj_path, has_sb, req_sb, has_ap, req_ap,
                                &eff_sb, &eff_ap, &clamped, NULL, 0);
    if (clamped && (has_sb || has_ap)) {
        th_send_error(h, id_node, -32602, "requested sandboxMode or approvalPolicy exceeds project policy");
        return;
    }

    bool create_wt = params ? csilk_json_as_bool(csilk_json_get(params, "createWorktree"), false) : false;
    const char* wt_name = params ? csilk_json_get_string(params, "worktreeName") : NULL;
    const char* base_ref = params ? csilk_json_get_string(params, "baseRef") : NULL;
    coding_worktree_info_t wt_info;
    memset(&wt_info, 0, sizeof(wt_info));
    bool used_wt = false;
    if (create_wt || (wt_name && wt_name[0])) {
        if (eff_sb == AI_SANDBOX_READ_ONLY) {
            th_send_error(h, id_node, -32003, "worktree creation disallowed in read-only sandbox");
            return;
        }
        char wt_err[256] = {0};
        if (coding_worktree_create(proj_path,
                                   (wt_name && wt_name[0]) ? wt_name : NULL,
                                   (base_ref && base_ref[0]) ? base_ref : NULL,
                                   &wt_info, wt_err, sizeof(wt_err)) != 0) {
            th_send_error(h, id_node, -32000, wt_err[0] ? wt_err : "worktree create failed");
            return;
        }
        snprintf(session_cwd, sizeof(session_cwd), "%s", wt_info.path);
        used_wt = true;
    }

    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    pico_cli_session_generate_id(meta.id, sizeof(meta.id));
    const char* title = params ? csilk_json_get_string(params, "title") : NULL;
    if (title && title[0]) snprintf(meta.title, sizeof(meta.title), "%s", title);
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", session_cwd);
    if (used_wt) {
        snprintf(meta.git_branch, sizeof(meta.git_branch), "%.*s", (int)(sizeof(meta.git_branch) - 1), wt_info.branch);
        snprintf(meta.git_commit, sizeof(meta.git_commit), "%s", wt_info.head_commit);
    }
    const char* model = params ? csilk_json_get_string(params, "model") : NULL;
    const char* provider = params ? csilk_json_get_string(params, "provider") : NULL;
    if (model && model[0]) snprintf(meta.model, sizeof(meta.model), "%s", model);
    if (provider && provider[0]) snprintf(meta.provider, sizeof(meta.provider), "%s", provider);
    meta.sandbox = eff_sb;
    meta.approval = eff_ap;
    meta.created_at = (int64_t)time(NULL);
    meta.updated_at = meta.created_at;

    csilk_json_t* empty_hist = csilk_json_array();
    int src = pico_cli_session_save(&meta, empty_hist);
    csilk_json_free(empty_hist);
    if (src != 0) {
        th_send_error(h, id_node, -32000, "failed to persist new session");
        return;
    }

    pthread_mutex_lock(&h->lock);
    th_entry_t* e = th_upsert_entry_locked(h, meta.id);
    if (e) {
        e->has_sandbox = true;
        e->sandbox = eff_sb;
        e->has_approval = true;
        e->approval = eff_ap;
        (void)th_catalog_save_entries(h);
    }
    th_refresh_session_cache_locked(h, false);
    const th_session_cache_t* sc = NULL;
    for (size_t i = 0; i < h->cache_count; i++) {
        if (strcmp(h->cache[i].thread_id, meta.id) == 0) {
            sc = &h->cache[i];
            break;
        }
    }
    th_session_cache_t sc_copy;
    memset(&sc_copy, 0, sizeof(sc_copy));
    if (sc) {
        sc_copy = *sc;
    } else {
        snprintf(sc_copy.thread_id, sizeof(sc_copy.thread_id), "%s", meta.id);
        snprintf(sc_copy.title, sizeof(sc_copy.title), "%s", meta.title);
        snprintf(sc_copy.workspace_root, sizeof(sc_copy.workspace_root), "%s", meta.workspace_root);
        sc_copy.created_at = meta.created_at;
        sc_copy.updated_at = meta.updated_at;
    }
    csilk_json_t* tj = th_build_thread_json(h, &sc_copy, e, proj_id, "idle");
    pthread_mutex_unlock(&h->lock);

    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_object(notif, "thread", csilk_json_copy(tj));
    th_send_notification(h, "thread/started", notif);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "thread", tj);
    th_send_result(h, id_node, res);
}

