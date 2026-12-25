#include "cli/app_server/app_server_fs_priv.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#ifdef __linux__
#include <errno.h>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

static void*
fs_watch_thread_main(void* arg)
{
    app_server_t* srv = (app_server_t*)arg;
    unsigned char buf[8192];
    for (;;) {
        pthread_mutex_lock(&srv->state_lock);
        bool stop = srv->fs_watch_stop;
        int  ifd = srv->fs_inotify_fd;
        pthread_mutex_unlock(&srv->state_lock);
        if (stop || ifd < 0) {
            break;
        }
        struct pollfd pfd = {.fd = ifd, .events = POLLIN, .revents = 0};
        int           pr = poll(&pfd, 1, 100);
        if (pr <= 0) {
            continue;
        }
        ssize_t n = read(ifd, buf, sizeof(buf));
        if (n <= 0) {
            continue;
        }
        size_t off = 0;
        while (off + sizeof(struct inotify_event) <= (size_t)n) {
            struct inotify_event ev;
            memcpy(&ev, buf + off, sizeof(ev));
            off += sizeof(ev) + ev.len;
            char wids[32][128];
            char bases[32][PATH_MAX];
            int  mcount = 0;
            pthread_mutex_lock(&srv->state_lock);
            for (int i = 0; i < 32; i++) {
                if (srv->fs_watches[i].active && srv->fs_watches[i].wd == ev.wd) {
                    snprintf(wids[mcount], sizeof(wids[0]), "%s", srv->fs_watches[i].watch_id);
                    snprintf(bases[mcount], sizeof(bases[0]), "%s", srv->fs_watches[i].path);
                    mcount++;
                }
            }
            pthread_mutex_unlock(&srv->state_lock);
            for (int m = 0; m < mcount; m++) {
                char changed[PATH_MAX + 256];
                if (ev.len > 0) {
                    const char* nm = (const char*)(buf + (off - ev.len));
                    snprintf(changed, sizeof(changed), "%.4095s/%.255s", bases[m], nm);
                } else {
                    snprintf(changed, sizeof(changed), "%.4095s", bases[m]);
                }
                csilk_json_t* notif = csilk_json_object();
                csilk_json_add_string(notif, "watchId", wids[m]);
                csilk_json_t* arr = csilk_json_array();
                csilk_json_array_append(arr, csilk_json_string_new(changed));
                csilk_json_add_array(notif, "changedPaths", arr);
                app_srv_send_notification(srv, "fs/changed", notif);
            }
        }
    }
    return NULL;
}
#endif

void
app_srv_handle_fs_watch(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    const char* wid = params ? csilk_json_get_string(params, "watchId") : NULL;
    if (!raw || !raw[0] || !wid || !wid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "path and watchId are required");
        return;
    }
    char abs[PATH_MAX];
    char err[256] = {0};
    if (app_server_fs_priv_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
#ifdef __linux__
    pthread_mutex_lock(&srv->state_lock);
    if (srv->fs_inotify_fd < 0 && !srv->fs_watch_thread_started) {
        srv->fs_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (srv->fs_inotify_fd < 0) {
            pthread_mutex_unlock(&srv->state_lock);
            app_srv_send_error_with_id(srv, id_node, -32005, "inotify_init1 failed");
            return;
        }
        srv->fs_watch_stop = false;
        if (pthread_create(&srv->fs_watch_thread, NULL, fs_watch_thread_main, srv) != 0) {
            close(srv->fs_inotify_fd);
            srv->fs_inotify_fd = -1;
            pthread_mutex_unlock(&srv->state_lock);
            app_srv_send_error_with_id(srv, id_node, -32005, "failed to start fs watch thread");
            return;
        }
        srv->fs_watch_thread_started = true;
    }
    int slot = -1;
    for (int i = 0; i < 32; i++) {
        if (srv->fs_watches[i].active && strcmp(srv->fs_watches[i].watch_id, wid) == 0) {
            (void)inotify_rm_watch(srv->fs_inotify_fd, srv->fs_watches[i].wd);
            srv->fs_watches[i].active = false;
            slot = i;
            break;
        }
        if (!srv->fs_watches[i].active && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32005, "max fs watches reached (32)");
        return;
    }
    int wd = inotify_add_watch(
        srv->fs_inotify_fd, abs, IN_CREATE | IN_MODIFY | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE);
    if (wd < 0) {
        pthread_mutex_unlock(&srv->state_lock);
        app_srv_send_error_with_id(srv, id_node, -32005, strerror(errno));
        return;
    }
    srv->fs_watches[slot].active = true;
    srv->fs_watches[slot].wd = wd;
    snprintf(srv->fs_watches[slot].watch_id, sizeof(srv->fs_watches[slot].watch_id), "%s", wid);
    snprintf(srv->fs_watches[slot].path, sizeof(srv->fs_watches[slot].path), "%s", abs);
    pthread_mutex_unlock(&srv->state_lock);
#endif
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", abs);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_fs_unwatch(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* wid = params ? csilk_json_get_string(params, "watchId") : NULL;
    if (!wid || !wid[0]) {
        app_srv_send_error_with_id(srv, id_node, -32602, "watchId is required");
        return;
    }
#ifdef __linux__
    pthread_mutex_lock(&srv->state_lock);
    for (int i = 0; i < 32; i++) {
        if (srv->fs_watches[i].active && strcmp(srv->fs_watches[i].watch_id, wid) == 0) {
            int rm_wd = srv->fs_watches[i].wd;
            srv->fs_watches[i].active = false;
            bool shared = false;
            for (int j = 0; j < 32; j++) {
                if (srv->fs_watches[j].active && srv->fs_watches[j].wd == rm_wd) {
                    shared = true;
                    break;
                }
            }
            if (!shared && srv->fs_inotify_fd >= 0) {
                (void)inotify_rm_watch(srv->fs_inotify_fd, rm_wd);
            }
            break;
        }
    }
    pthread_mutex_unlock(&srv->state_lock);
#endif
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_fs_watches_shutdown(app_server_t* srv)
{
#ifdef __linux__
    pthread_mutex_lock(&srv->state_lock);
    bool      started = srv->fs_watch_thread_started;
    pthread_t th = srv->fs_watch_thread;
    srv->fs_watch_stop = true;
    int ifd = srv->fs_inotify_fd;
    srv->fs_watch_thread_started = false;
    pthread_mutex_unlock(&srv->state_lock);
    if (started) {
        pthread_join(th, NULL);
    }
    pthread_mutex_lock(&srv->state_lock);
    if (ifd >= 0) {
        close(ifd);
    }
    srv->fs_inotify_fd = -1;
    memset(srv->fs_watches, 0, sizeof(srv->fs_watches));
    pthread_mutex_unlock(&srv->state_lock);
#else
    (void)srv;
#endif
}
