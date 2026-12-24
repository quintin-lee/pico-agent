#include "cli/app_server/app_server_priv.h"
#include "cli/config/coding_config_priv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static unsigned s_ext_seq = 0;

static bool
is_safe_id(const char* id)
{
    if (!id || !id[0] || strlen(id) > 120) {
        return false;
    }
    for (const char* p = id; *p; p++) {
        if (*p == '/' || *p == '\\' || (*p == '.' && p[1] == '.')) {
            return false;
        }
    }
    return true;
}

static bool
sessions_dir_path(char* out, size_t cap)
{
    char home[PATH_MAX];
    if (!pico_cfg_get_pico_home(home, sizeof(home))) {
        return false;
    }
    (void)mkdir(home, 0700);
    if (snprintf(out, cap, "%s/sessions", home) >= (int)cap) {
        return false;
    }
    (void)mkdir(out, 0700);
    return true;
}

static bool
thread_ext_path(const char* thread_id, char* out, size_t cap)
{
    if (!is_safe_id(thread_id)) {
        return false;
    }
    char dir[PATH_MAX];
    if (!sessions_dir_path(dir, sizeof(dir))) {
        return false;
    }
    return snprintf(out, cap, "%s/%s.ext.json", dir, thread_id) < (int)cap;
}

static bool
sections_path(char* out, size_t cap)
{
    char home[PATH_MAX];
    if (!pico_cfg_get_pico_home(home, sizeof(home))) {
        return false;
    }
    (void)mkdir(home, 0700);
    return snprintf(out, cap, "%s/thread_sections.json", home) < (int)cap;
}

static csilk_json_t*
read_json_or_empty(const char* path)
{
    csilk_json_t* d = pico_cfg_read_json_file(path);
    if (!d || !csilk_json_is_object(d)) {
        csilk_json_free(d);
        return csilk_json_object();
    }
    csilk_json_t* mut = csilk_json_copy(d);
    csilk_json_free(d);
    return mut ? mut : csilk_json_object();
}

static int
write_json_atomic(const char* path, const csilk_json_t* doc)
{
    char tmp[PATH_MAX + 32];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t slen = 0;
    char*  data = csilk_json_serialize(doc, &slen);
    if (!data) {
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        free(data);
        return -1;
    }
    size_t off = 0;
    int    rc = 0;
    while (off < slen) {
        ssize_t w = write(fd, data + off, slen - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    free(data);
    if (close(fd) != 0) rc = -1;
    if (rc != 0 || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}

static void
gen_id(const char* pfx, char* out, size_t cap)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    s_ext_seq++;
    snprintf(out, cap, "%s_%lld_%u", pfx, (long long)ts.tv_sec, s_ext_seq);
}

void
app_srv_handle_thread_attachment_add(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char*         tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char*         atype = params ? csilk_json_get_string(params, "attachmentType") : NULL;
    const char*         ikey = params ? csilk_json_get_string(params, "identityKey") : NULL;
    const csilk_json_t* payload = params ? csilk_json_get(params, "payload") : NULL;
    if (!tid || !atype || !ikey || !payload) {
        app_srv_send_error_with_id(srv, id_node, -32602, "threadId, attachmentType, identityKey, payload required");
        return;
    }
    char path[PATH_MAX];
    if (!thread_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* doc = read_json_or_empty(path);
    csilk_json_t* arr = csilk_json_get_array(doc, "attachments");
    csilk_json_t* next_arr = csilk_json_array();
    csilk_json_t* existing = NULL;
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         et = csilk_json_get_string(it, "attachmentType");
            const char*         ek = csilk_json_get_string(it, "identityKey");
            if (!existing && et && ek && strcmp(et, atype) == 0 && strcmp(ek, ikey) == 0) {
                existing = csilk_json_copy((csilk_json_t*)it);
                csilk_json_array_append(next_arr, csilk_json_copy((csilk_json_t*)it));
            } else {
                csilk_json_array_append(next_arr, csilk_json_copy((csilk_json_t*)it));
            }
        }
    }
    const char*   outcome = "existing";
    csilk_json_t* chosen = existing;
    if (!chosen) {
        outcome = "created";
        char aid[64];
        gen_id("att", aid, sizeof(aid));
        chosen = csilk_json_object();
        csilk_json_add_string(chosen, "id", aid);
        csilk_json_add_string(chosen, "attachmentType", atype);
        csilk_json_add_string(chosen, "identityKey", ikey);
        csilk_json_add_object(chosen, "payload", csilk_json_copy((csilk_json_t*)payload));
        csilk_json_add_int(chosen, "createdAt", (int64_t)time(NULL));
        csilk_json_array_append(next_arr, csilk_json_copy(chosen));
        csilk_json_replace_object(doc, "attachments", next_arr);
        (void)write_json_atomic(path, doc);
    } else {
        csilk_json_free(next_arr);
    }
    csilk_json_free(doc);
    pthread_mutex_unlock(&srv->state_lock);

    const char*   aid_str = csilk_json_get_string(chosen, "id");
    csilk_json_t* notif = csilk_json_object();
    csilk_json_add_string(notif, "threadId", tid);
    csilk_json_add_string(notif, "attachmentId", aid_str ? aid_str : "");
    csilk_json_add_string(notif, "attachmentType", atype);
    csilk_json_add_string(notif, "identityKey", ikey);
    csilk_json_add_string(notif, "operation", strcmp(outcome, "created") == 0 ? "added" : "existing");
    app_srv_send_notification(srv, "thread/attachment/updated", notif);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_object(res, "attachment", chosen);
    csilk_json_add_string(res, "outcome", outcome);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_attachment_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    char        path[PATH_MAX];
    if (!thread_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    csilk_json_t* doc = read_json_or_empty(path);
    csilk_json_t* arr = csilk_json_get_array(doc, "attachments");
    csilk_json_t* data = arr ? csilk_json_copy(arr) : csilk_json_array();
    csilk_json_free(doc);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "data", data);
    csilk_json_add_null(res, "nextCursor");
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_attachment_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* atype = params ? csilk_json_get_string(params, "attachmentType") : NULL;
    const char* ikey = params ? csilk_json_get_string(params, "identityKey") : NULL;
    char        path[PATH_MAX];
    if (!thread_ext_path(tid, path, sizeof(path)) || !atype || !ikey) {
        app_srv_send_error_with_id(srv, id_node, -32602, "threadId, attachmentType, identityKey required");
        return;
    }
    char removed_id[64] = {0};
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* doc = read_json_or_empty(path);
    csilk_json_t* arr = csilk_json_get_array(doc, "attachments");
    csilk_json_t* next_arr = csilk_json_array();
    if (arr && csilk_json_is_array(arr)) {
        size_t n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         et = csilk_json_get_string(it, "attachmentType");
            const char*         ek = csilk_json_get_string(it, "identityKey");
            if (et && ek && strcmp(et, atype) == 0 && strcmp(ek, ikey) == 0) {
                const char* rid = csilk_json_get_string(it, "id");
                if (rid) snprintf(removed_id, sizeof(removed_id), "%s", rid);
                continue;
            }
            csilk_json_array_append(next_arr, csilk_json_copy((csilk_json_t*)it));
        }
    }
    csilk_json_replace_object(doc, "attachments", next_arr);
    (void)write_json_atomic(path, doc);
    csilk_json_free(doc);
    pthread_mutex_unlock(&srv->state_lock);

    if (removed_id[0]) {
        csilk_json_t* notif = csilk_json_object();
        csilk_json_add_string(notif, "threadId", tid);
        csilk_json_add_string(notif, "attachmentId", removed_id);
        csilk_json_add_string(notif, "attachmentType", atype);
        csilk_json_add_string(notif, "identityKey", ikey);
        csilk_json_add_string(notif, "operation", "removed");
        app_srv_send_notification(srv, "thread/attachment/updated", notif);
    }
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_handle_thread_attachment_owner_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* atype = params ? csilk_json_get_string(params, "attachmentType") : NULL;
    const char* ikey = params ? csilk_json_get_string(params, "identityKey") : NULL;
    if (!atype || !ikey) {
        app_srv_send_error_with_id(srv, id_node, -32602, "attachmentType and identityKey required");
        return;
    }
    csilk_json_t* data = csilk_json_array();
    char          dir_path[PATH_MAX];
    if (sessions_dir_path(dir_path, sizeof(dir_path))) {
        DIR* dir = opendir(dir_path);
        if (dir) {
            struct dirent* ent;
            while ((ent = readdir(dir)) != NULL) {
                size_t len = strlen(ent->d_name);
                if (len <= 9 || strcmp(ent->d_name + len - 9, ".ext.json") != 0) {
                    continue;
                }
                char fp[PATH_MAX];
                if (snprintf(fp, sizeof(fp), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(fp)) {
                    continue;
                }
                csilk_json_t* doc = read_json_or_empty(fp);
                csilk_json_t* arr = csilk_json_get_array(doc, "attachments");
                bool          match = false;
                if (arr && csilk_json_is_array(arr)) {
                    size_t n = csilk_json_array_size(arr);
                    for (size_t i = 0; i < n; i++) {
                        const csilk_json_t* it = csilk_json_array_get(arr, i);
                        const char*         et = csilk_json_get_string(it, "attachmentType");
                        const char*         ek = csilk_json_get_string(it, "identityKey");
                        if (et && ek && strcmp(et, atype) == 0 && strcmp(ek, ikey) == 0) {
                            match = true;
                            break;
                        }
                    }
                }
                csilk_json_free(doc);
                if (match) {
                    char tid[128];
                    size_t tlen = len - 9;
                    if (tlen >= sizeof(tid)) tlen = sizeof(tid) - 1;
                    memcpy(tid, ent->d_name, tlen);
                    tid[tlen] = '\0';
                    csilk_json_array_append(data, csilk_json_string_new(tid));
                }
            }
            closedir(dir);
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "data", data);
    csilk_json_add_null(res, "nextCursor");
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_thread_section_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    (void)params;
    char path[PATH_MAX];
    if (!sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    csilk_json_t* doc = read_json_or_empty(path);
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
    if (!sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    char sid[64];
    gen_id("sec", sid, sizeof(sid));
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
    csilk_json_t* doc = read_json_or_empty(path);
    csilk_json_t* arr = csilk_json_get_array(doc, "sections");
    csilk_json_t* next_arr = arr ? csilk_json_copy(arr) : csilk_json_array();
    csilk_json_array_append(next_arr, csilk_json_copy(sec));
    csilk_json_replace_object(doc, "sections", next_arr);
    (void)write_json_atomic(path, doc);
    csilk_json_free(doc);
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
    if (!sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    csilk_json_t* updated = NULL;
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* doc = read_json_or_empty(path);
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
        (void)write_json_atomic(path, doc);
    } else {
        csilk_json_free(next_arr);
    }
    csilk_json_free(doc);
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
    if (!sections_path(path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to resolve sections path");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* doc = read_json_or_empty(path);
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
    (void)write_json_atomic(path, doc);
    csilk_json_free(doc);
    pthread_mutex_unlock(&srv->state_lock);
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_handle_thread_section_move(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* tid = params ? csilk_json_get_string(params, "threadId") : NULL;
    const char* sid = params ? csilk_json_get_string(params, "sectionId") : NULL;
    char        epath[PATH_MAX];
    if (!thread_ext_path(tid, epath, sizeof(epath))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* doc = read_json_or_empty(epath);
    if (sid && sid[0]) {
        csilk_json_replace_object(doc, "sectionId", csilk_json_string_new(sid));
    } else {
        csilk_json_replace_object(doc, "sectionId", csilk_json_null());
    }
    (void)write_json_atomic(epath, doc);
    csilk_json_free(doc);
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
    if (!thread_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    csilk_json_t*       doc = read_json_or_empty(path);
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
    if (!thread_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    const char*         obj_str = params ? csilk_json_get_string(params, "objective") : NULL;
    const char*         status_str = params ? csilk_json_get_string(params, "status") : NULL;
    const csilk_json_t* tb_node = params ? csilk_json_get(params, "tokenBudget") : NULL;
    int64_t             now = (int64_t)time(NULL);

    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t*       doc = read_json_or_empty(path);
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
    (void)write_json_atomic(path, doc);
    csilk_json_free(doc);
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
    if (!thread_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    bool cleared = false;
    pthread_mutex_lock(&srv->state_lock);
    csilk_json_t* doc = read_json_or_empty(path);
    const csilk_json_t* prev = csilk_json_get_object(doc, "goal");
    if (prev && csilk_json_is_object(prev)) {
        cleared = true;
        csilk_json_replace_object(doc, "goal", csilk_json_null());
        (void)write_json_atomic(path, doc);
    }
    csilk_json_free(doc);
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
