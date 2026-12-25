#include "cli/app_server/app_server_thread_ext_priv.h"

#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

void
app_srv_handle_thread_section_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    (void)params;
    char path[PATH_MAX];
    if (!app_server_thread_ext_priv_sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    int lfd = app_server_thread_ext_priv_lock(path, false);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
    app_server_thread_ext_priv_unlock(lfd);
    csilk_json_t* arr = csilk_json_get_array(doc, "sections");
    csilk_json_t* data = arr ? csilk_json_copy(arr) : csilk_json_array();
    csilk_json_free(doc);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "data", data);
    csilk_json_add_null(res, "nextCursor");
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_section_create(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!name || !name[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "name is required");
        return;
    }
    char path[PATH_MAX];
    if (!app_server_thread_ext_priv_sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    char sid[64];
    app_server_thread_ext_priv_gen_id("sec", sid, sizeof(sid));
    csilk_json_t* sec = csilk_json_object();
    csilk_json_add_string(sec, "id", sid);
    csilk_json_add_string(sec, "name", name);
    const csilk_json_t* app = params ? csilk_json_get(params, "appearance") : NULL;
    if (app && csilk_json_is_object(app)) {
        csilk_json_add_object(sec, "appearance", csilk_json_copy((csilk_json_t*)app));
    } else {
        csilk_json_add_null(sec, "appearance");
    }

    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(path, true);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
    csilk_json_t* arr = csilk_json_get_array(doc, "sections");
    csilk_json_t* next_arr = arr ? csilk_json_copy(arr) : csilk_json_array();
    csilk_json_array_append(next_arr, csilk_json_copy(sec));
    csilk_json_replace_object(doc, "sections", next_arr);
    (void)app_server_thread_ext_priv_write_json_atomic(path, doc);
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "section", sec);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_section_update(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "sectionId") : NULL;
    const char* name = params ? csilk_json_get_string(params, "name") : NULL;
    if (!sid || !sid[0] || !name || !name[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "sectionId and name are required");
        return;
    }
    char path[PATH_MAX];
    if (!app_server_thread_ext_priv_sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    csilk_json_t* updated = NULL;
    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(path, true);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
    csilk_json_t* arr = csilk_json_get_array(doc, "sections");
    csilk_json_t* next_arr = csilk_json_array();
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         id = csilk_json_get_string(it, "id");
            if (id && strcmp(id, sid) == 0) {
                csilk_json_t* cp = csilk_json_copy((csilk_json_t*)it);
                csilk_json_replace_object(cp, "name", csilk_json_string_new(name));
                const csilk_json_t* app = csilk_json_get(params, "appearance");
                if (app) {
                    csilk_json_replace_object(cp, "appearance", csilk_json_copy((csilk_json_t*)app));
                }
                updated = csilk_json_copy(cp);
                csilk_json_array_append(next_arr, cp);
            } else {
                csilk_json_array_append(next_arr, csilk_json_copy((csilk_json_t*)it));
            }
        }
    }
    if (updated) {
        csilk_json_replace_object(doc, "sections", next_arr);
        (void)app_server_thread_ext_priv_write_json_atomic(path, doc);
    } else {
        csilk_json_free(next_arr);
    }
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
    pthread_mutex_unlock(&srv->state_lock);

    if (!updated) {
        app_srv_send_error_with_id(srv, id_node, -32004, "section not found");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "section", updated);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_section_delete(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* sid = params ? csilk_json_get_string(params, "sectionId") : NULL;
    if (!sid || !sid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "sectionId is required");
        return;
    }
    char path[PATH_MAX];
    if (!app_server_thread_ext_priv_sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(path, true);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
    csilk_json_t* arr = csilk_json_get_array(doc, "sections");
    csilk_json_t* next_arr = csilk_json_array();
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         id = csilk_json_get_string(it, "id");
            if (id && strcmp(id, sid) == 0) {
                continue;
            }
            csilk_json_array_append(next_arr, csilk_json_copy((csilk_json_t*)it));
        }
    }
    csilk_json_replace_object(doc, "sections", next_arr);
    (void)app_server_thread_ext_priv_write_json_atomic(path, doc);
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
    pthread_mutex_unlock(&srv->state_lock);
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_handle_thread_section_move(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* sid = params ? csilk_json_get_string(params, "sectionId") : NULL;
    char        epath[PATH_MAX];
    if (!app_server_thread_ext_priv_ext_path(tid, epath, sizeof(epath))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(epath, true);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(epath);
    if (sid && sid[0]) {
        csilk_json_replace_object(doc, "sectionId", csilk_json_string_new(sid));
    } else {
        csilk_json_replace_object(doc, "sectionId", csilk_json_null());
    }
    (void)app_server_thread_ext_priv_write_json_atomic(epath, doc);
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_string(notif, "threadId", tid);
    if (sid && sid[0]) {
        csilk_json_add_string(notif, "sectionId", sid);
    } else {
        csilk_json_add_null(notif, "sectionId");
    }
    app_srv_send_notification(srv, "thread/section/changed", notif);
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_handle_thread_goal_get(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    char        path[PATH_MAX];
    if (!app_server_thread_ext_priv_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    int lfd = app_server_thread_ext_priv_lock(path, false);
    csilk_json_t*       doc = app_server_thread_ext_priv_read_json_or_empty(path);
    app_server_thread_ext_priv_unlock(lfd);
    const csilk_json_t* goal = csilk_json_get(doc, "goal");
    csilk_json_t*       res = csilk_json_object();
    if (goal && csilk_json_is_object(goal)) {
        csilk_json_add_object(res, "goal", csilk_json_copy((csilk_json_t*)goal));
    } else {
        csilk_json_add_null(res, "goal");
    }
    csilk_json_free(doc);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_goal_set(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    char        path[PATH_MAX];
    if (!app_server_thread_ext_priv_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    const char*         obj_str = params ? csilk_json_get_string(params, "objective") : NULL;
    const char*         status_str = params ? csilk_json_get_string(params, "status") : NULL;
    const csilk_json_t* tb_node = params ? csilk_json_get(params, "tokenBudget") : NULL;
    int64_t             now = (int64_t)time(NULL);

    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(path, true);
    csilk_json_t*       doc = app_server_thread_ext_priv_read_json_or_empty(path);
    const csilk_json_t* prev = csilk_json_get_object(doc, "goal");
    csilk_json_t*       goal = (prev && csilk_json_is_object(prev))
                                   ? csilk_json_copy((csilk_json_t*)prev)
                                   : csilk_json_object();
    csilk_json_replace_object(goal, "threadId", csilk_json_string_new(tid));
    if (obj_str) {
        csilk_json_replace_object(goal, "objective", csilk_json_string_new(obj_str));
    } else if (!csilk_json_get(goal, "objective")) {
        csilk_json_replace_object(goal, "objective", csilk_json_string_new(""));
    }
    if (status_str && status_str[0]) {
        csilk_json_replace_object(goal, "status", csilk_json_string_new(status_str));
    } else if (!csilk_json_get(goal, "status")) {
        csilk_json_replace_object(goal, "status", csilk_json_string_new("active"));
    }
    if (tb_node) {
        if (csilk_json_is_number(tb_node)) {
            csilk_json_replace_object(goal, "tokenBudget", csilk_json_number((double)csilk_json_as_int64(tb_node, 0)));
        } else if (csilk_json_is_null(tb_node)) {
            csilk_json_replace_object(goal, "tokenBudget", csilk_json_null());
        }
    }
    if (!csilk_json_get(goal, "tokensUsed")) {
        csilk_json_replace_object(goal, "tokensUsed", csilk_json_number(0));
    }
    if (!csilk_json_get(goal, "timeUsedSeconds")) {
        csilk_json_replace_object(goal, "timeUsedSeconds", csilk_json_number(0));
    }
    if (!csilk_json_get(goal, "createdAt")) {
        csilk_json_replace_object(goal, "createdAt", csilk_json_number((double)now));
    }
    csilk_json_replace_object(goal, "updatedAt", csilk_json_number((double)now));
    csilk_json_replace_object(doc, "goal", csilk_json_copy(goal));
    (void)app_server_thread_ext_priv_write_json_atomic(path, doc);
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
    pthread_mutex_unlock(&srv->state_lock);

    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_string(notif, "threadId", tid);
    csilk_json_add_object(notif, "goal", csilk_json_copy(goal));
    app_srv_send_notification(srv, "thread/goal/updated", notif);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "goal", goal);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_goal_clear(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    char        path[PATH_MAX];
    if (!app_server_thread_ext_priv_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    bool cleared = false;
    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(path, true);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
    const csilk_json_t* prev = csilk_json_get_object(doc, "goal");
    if (prev && csilk_json_is_object(prev)) {
        cleared = true;
        csilk_json_replace_object(doc, "goal", csilk_json_null());
        (void)app_server_thread_ext_priv_write_json_atomic(path, doc);
    }
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
    pthread_mutex_unlock(&srv->state_lock);

    if (cleared) {
        csilk_json_t* notif = csilk_json_object();
        csilk_json_add_string(notif, "threadId", tid);
        app_srv_send_notification(srv, "thread/goal/cleared", notif);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "cleared", cleared);
    app_srv_send_result_with_id(srv, id_node, res);
}
