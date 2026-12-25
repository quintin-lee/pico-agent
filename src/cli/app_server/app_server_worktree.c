#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "services/ai/coding/worktree/coding_worktree.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
wt_to_json(csilk_json_t* o, const coding_worktree_info_t* w)
{
    csilk_json_add_string(o, "name", w->name);
    csilk_json_add_string(o, "branch", w->branch);
    csilk_json_add_string(o, "path", w->path);
    csilk_json_add_string(o, "head_commit", w->head_commit);
    csilk_json_add_string(o, "base_repo", w->base_repo);
    csilk_json_add_bool(o, "is_main", w->is_main);
    csilk_json_add_bool(o, "is_managed", w->is_managed);
    csilk_json_add_bool(o, "is_detached", w->is_detached);
    csilk_json_add_bool(o, "is_dirty", w->is_dirty);
    csilk_json_add_int(o, "dirty_count", w->dirty_count);
    csilk_json_add_int(o, "ahead_count", w->ahead_count);
    csilk_json_add_int(o, "behind_count", w->behind_count);
}

static void
copy_ws(app_server_t* srv, char* out, size_t cap)
{
    pthread_mutex_lock(&srv->state_lock);
    snprintf(out, cap, "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
}

void
app_srv_handle_worktree_list(app_server_t* srv, const csilk_json_t* id_node)
{
    char ws[PATH_MAX];
    copy_ws(srv, ws, sizeof(ws));
    coding_worktree_info_t items[64];
    size_t                 cnt = 0;
    char                   err[256] = {0};
    if (coding_worktree_list(ws, items, 64, &cnt, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "worktree list failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        wt_to_json(o, &items[i]);
        csilk_json_add_item(arr, o);
    }
    csilk_json_add_array(res, "worktrees", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

static bool
wt_deny_if_readonly(app_server_t* srv, const csilk_json_t* id_node)
{
    pthread_mutex_lock(&srv->state_lock);
    bool ro = (srv->sandbox == AI_SANDBOX_READ_ONLY);
    pthread_mutex_unlock(&srv->state_lock);
    if (ro) {
        app_srv_send_error_with_id(srv, id_node, -32003, "worktree mutation disallowed in read-only sandbox");
        return true;
    }
    return false;
}

void
app_srv_handle_worktree_create(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (wt_deny_if_readonly(srv, id_node)) return;
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    const char* base_ref = params ? csilk_json_get_string(params, "base_ref") : NULL;
    bool        switch_ws = params ? (csilk_json_get_bool(params, "switch_workspace") != 0) : false;

    char ws[PATH_MAX];
    copy_ws(srv, ws, sizeof(ws));
    coding_worktree_info_t info;
    char                   err[256] = {0};
    if (coding_worktree_create(ws, name, base_ref, &info, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "worktree create failed");
        return;
    }
    if (switch_ws && info.path[0]) {
        pthread_mutex_lock(&srv->state_lock);
        snprintf(srv->workspace_root, sizeof(srv->workspace_root), "%s", info.path);
        pico_coding_config_load(srv->workspace_root, NULL, &srv->coding_cfg);
        pthread_mutex_unlock(&srv->state_lock);
    }
    csilk_json_t* res = csilk_json_object();
    wt_to_json(res, &info);
    csilk_json_add_bool(res, "switched", switch_ws);
    if (switch_ws) {
        csilk_json_add_string(res, "workspace_root", info.path);
    }
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_worktree_diff(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* target = params ? (csilk_json_get_string(params, "name")
                                       ? csilk_json_get_string(params, "name")
                                       : csilk_json_get_string(params, "path"))
                                : NULL;
    char ws[PATH_MAX];
    copy_ws(srv, ws, sizeof(ws));
    char* diff = NULL;
    char* stat = NULL;
    char  err[256] = {0};
    if (coding_worktree_diff(ws, target, &diff, &stat, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "worktree diff failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "stat", stat ? stat : "");
    csilk_json_add_string(res, "diff", diff ? diff : "");
    free(diff);
    free(stat);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_worktree_apply(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    bool dry_run_chk = params ? (csilk_json_get_bool(params, "dry_run") != 0) : false;
    if (!dry_run_chk && wt_deny_if_readonly(srv, id_node)) return;
    const char* target = params ? (csilk_json_get_string(params, "name")
                                       ? csilk_json_get_string(params, "name")
                                       : csilk_json_get_string(params, "path"))
                                : NULL;
    bool dry_run = params ? (csilk_json_get_bool(params, "dry_run") != 0) : false;
    char ws[PATH_MAX];
    copy_ws(srv, ws, sizeof(ws));
    char err[256] = {0};
    if (coding_worktree_apply(ws, target, dry_run, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "worktree apply failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "dry_run", dry_run);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_worktree_merge(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (wt_deny_if_readonly(srv, id_node)) return;
    const char* target = params ? (csilk_json_get_string(params, "name")
                                       ? csilk_json_get_string(params, "name")
                                       : csilk_json_get_string(params, "path"))
                                : NULL;
    bool        squash = params ? (csilk_json_get_bool(params, "squash") != 0) : false;
    bool        del_after = params ? (csilk_json_get_bool(params, "delete_after") != 0) : false;
    const char* msg = params ? csilk_json_get_string(params, "message") : NULL;
    char        ws[PATH_MAX];
    copy_ws(srv, ws, sizeof(ws));
    char err[256] = {0};
    if (coding_worktree_merge(ws, target, squash, msg, del_after, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "worktree merge failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_worktree_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (wt_deny_if_readonly(srv, id_node)) return;
    const char* target = params ? (csilk_json_get_string(params, "name")
                                       ? csilk_json_get_string(params, "name")
                                       : csilk_json_get_string(params, "path"))
                                : NULL;
    bool force = params ? (csilk_json_get_bool(params, "force") != 0) : false;
    bool del_branch = params ? (csilk_json_get_bool(params, "delete_branch") != 0) : force;
    char ws[PATH_MAX];
    copy_ws(srv, ws, sizeof(ws));
    char err[256] = {0};
    if (coding_worktree_remove(ws, target, force, del_branch, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "worktree remove failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_worktree_clean(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    if (wt_deny_if_readonly(srv, id_node)) return;
    bool   force = params ? (csilk_json_get_bool(params, "force") != 0) : false;
    char   ws[PATH_MAX];
    size_t removed = 0;
    copy_ws(srv, ws, sizeof(ws));
    char err[256] = {0};
    if (coding_worktree_clean(ws, force, &removed, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "worktree clean failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_number(res, "removed", (double)removed);
    app_srv_send_result_with_id(srv, id_node, res);
}
