#include "cli/app_server/app_server_thread_ext_priv.h"
#include "cli/config/coding_config_priv.h"
#include "cli/session/coding_session.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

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

bool
app_server_thread_ext_priv_sessions_dir_path(char* out, size_t cap)
{
    if (!pico_cli_session_get_dir(out, cap)) {
        return false;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", out) >= (int)sizeof(tmp)) {
        return false;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0700);
    return true;
}

int
app_server_thread_ext_priv_lock(const char* path, bool exclusive)
{
    if (!path || !path[0]) {
        return -1;
    }
    char lpath[PATH_MAX + 8];
    if (snprintf(lpath, sizeof(lpath), "%s.lock", path) >= (int)sizeof(lpath)) {
        return -1;
    }
    int fd = open(lpath, O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        return -1;
    }
    int op = exclusive ? LOCK_EX : LOCK_SH;
    while (flock(fd, op) != 0) {
        if (errno != EINTR) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

void
app_server_thread_ext_priv_unlock(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
    }
}

bool
app_server_thread_ext_priv_ext_path(const char* thread_id, char* out, size_t cap)
{
    if (!is_safe_id(thread_id)) {
        return false;
    }
    char dir[PATH_MAX];
    if (!app_server_thread_ext_priv_sessions_dir_path(dir, sizeof(dir))) {
        return false;
    }
    return snprintf(out, cap, "%s/%s.ext.json", dir, thread_id) < (int)cap;
}

bool
app_server_thread_ext_priv_sections_path(char* out, size_t cap)
{
    char home[PATH_MAX];
    if (!pico_cfg_get_pico_home(home, sizeof(home))) {
        return false;
    }
    (void)mkdir(home, 0700);
    return snprintf(out, cap, "%s/thread_sections.json", home) < (int)cap;
}

csilk_json_t*
app_server_thread_ext_priv_read_json_or_empty(const char* path)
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

int
app_server_thread_ext_priv_write_json_atomic(const char* path, const csilk_json_t* doc)
{
    static _Atomic unsigned s_tmp_seq = 0;
    unsigned seq = atomic_fetch_add(&s_tmp_seq, 1) + 1;
    char tmp[PATH_MAX + 48];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%u", path, (long)getpid(), seq) >= (int)sizeof(tmp)) {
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

void
app_server_thread_ext_priv_gen_id(const char* pfx, char* out, size_t cap)
{
    static unsigned s_ext_seq = 0;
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
    if (!app_server_thread_ext_priv_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(path, true);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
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
        app_server_thread_ext_priv_gen_id("att", aid, sizeof(aid));
        chosen = csilk_json_object();
        csilk_json_add_string(chosen, "id", aid);
        csilk_json_add_string(chosen, "attachmentType", atype);
        csilk_json_add_string(chosen, "identityKey", ikey);
        csilk_json_add_object(chosen, "payload", csilk_json_copy((csilk_json_t*)payload));
        csilk_json_add_int(chosen, "createdAt", (int64_t)time(NULL));
        csilk_json_array_append(next_arr, csilk_json_copy(chosen));
        csilk_json_replace_object(doc, "attachments", next_arr);
        (void)app_server_thread_ext_priv_write_json_atomic(path, doc);
    } else {
        csilk_json_free(next_arr);
    }
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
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
    if (!app_server_thread_ext_priv_ext_path(tid, path, sizeof(path))) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid threadId");
        return;
    }
    int lfd = app_server_thread_ext_priv_lock(path, false);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
    app_server_thread_ext_priv_unlock(lfd);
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
    if (!app_server_thread_ext_priv_ext_path(tid, path, sizeof(path)) || !atype || !ikey) {
        app_srv_send_error_with_id(srv, id_node, -32602, "threadId, attachmentType, identityKey required");
        return;
    }
    char removed_id[64] = {0};
    pthread_mutex_lock(&srv->state_lock);
    int lfd = app_server_thread_ext_priv_lock(path, true);
    csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(path);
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
    (void)app_server_thread_ext_priv_write_json_atomic(path, doc);
    csilk_json_free(doc);
    app_server_thread_ext_priv_unlock(lfd);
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
    if (app_server_thread_ext_priv_sessions_dir_path(dir_path, sizeof(dir_path))) {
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
                int lfd = app_server_thread_ext_priv_lock(fp, false);
                csilk_json_t* doc = app_server_thread_ext_priv_read_json_or_empty(fp);
                app_server_thread_ext_priv_unlock(lfd);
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
