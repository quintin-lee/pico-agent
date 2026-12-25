#include "cli/app_server/app_server_fs_priv.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int
remove_recursive(const char* path, bool recursive, bool force)
{
    if (app_server_fs_priv_is_protected(path)) {
        errno = EACCES;
        return -1;
    }
    struct stat lst;
    if (lstat(path, &lst) != 0) {
        if (errno == ENOENT && force) {
            return 0;
        }
        return -1;
    }
    if (S_ISDIR(lst.st_mode)) {
        if (!recursive) {
            return rmdir(path);
        }
        DIR* dir = opendir(path);
        if (!dir) {
            return -1;
        }
        struct dirent* ent;
        int            rc = 0;
        while ((ent = readdir(dir)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }
            char child[PATH_MAX];
            if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) >= (int)sizeof(child)) {
                rc = -1;
                break;
            }
            if (remove_recursive(child, true, force) != 0) {
                rc = -1;
                break;
            }
        }
        closedir(dir);
        if (rc != 0) {
            return -1;
        }
        return rmdir(path);
    }
    return unlink(path);
}

static int
copy_file_bytes(const char* src, const char* dst)
{
    if (app_server_fs_priv_is_protected(dst)) {
        errno = EACCES;
        return -1;
    }
    int in_fd = open(src, O_RDONLY | O_NOFOLLOW);
    if (in_fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(in_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(in_fd);
        errno = EINVAL;
        return -1;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, st.st_mode & 0777);
    if (out_fd < 0) {
        close(in_fd);
        return -1;
    }
    unsigned char buf[16384];
    ssize_t       n;
    int           rc = 0;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(out_fd, buf + off, (size_t)n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                rc = -1;
                break;
            }
            off += (size_t)w;
        }
        if (rc != 0) break;
    }
    if (n < 0) rc = -1;
    close(in_fd);
    if (close(out_fd) != 0) rc = -1;
    return rc;
}

static int
copy_recursive(const char* src, const char* dst, bool recursive)
{
    if (app_server_fs_priv_is_protected(dst)) {
        errno = EACCES;
        return -1;
    }
    struct stat st;
    if (lstat(src, &st) != 0) {
        return -1;
    }
    if (S_ISLNK(st.st_mode)) {
        errno = ELOOP;
        return -1;
    }
    if (S_ISDIR(st.st_mode)) {
        if (!recursive) {
            errno = EISDIR;
            return -1;
        }
        char src_real[PATH_MAX] = {0}, dst_real[PATH_MAX] = {0};
        struct stat dst_st;
        if (lstat(dst, &dst_st) == 0) {
            if (S_ISLNK(dst_st.st_mode)) {
                errno = ELOOP;
                return -1;
            }
            if (!S_ISDIR(dst_st.st_mode)) {
                errno = ENOTDIR;
                return -1;
            }
        }
        if (realpath(src, src_real) != NULL) {
            char dst_parent[PATH_MAX];
            snprintf(dst_parent, sizeof(dst_parent), "%s", dst);
            if (realpath(dst, dst_real) == NULL) {
                char* sl = strrchr(dst_parent, '/');
                if (sl && sl != dst_parent) {
                    *sl = '\0';
                    if (realpath(dst_parent, dst_real) == NULL) {
                        dst_real[0] = '\0';
                    }
                }
            }
            if (dst_real[0]) {
                size_t srl = strlen(src_real);
                if (strcmp(dst_real, src_real) == 0 ||
                    (strncmp(dst_real, src_real, srl) == 0 && dst_real[srl] == '/')) {
                    errno = EINVAL;
                    return -1;
                }
            }
        }
        if (mkdir(dst, st.st_mode & 0777) != 0 && errno != EEXIST) {
            return -1;
        }
        DIR* dir = opendir(src);
        if (!dir) {
            return -1;
        }
        struct dirent* ent;
        int            rc = 0;
        while ((ent = readdir(dir)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }
            char s_child[PATH_MAX], d_child[PATH_MAX];
            if (snprintf(s_child, sizeof(s_child), "%s/%s", src, ent->d_name) >= (int)sizeof(s_child) ||
                snprintf(d_child, sizeof(d_child), "%s/%s", dst, ent->d_name) >= (int)sizeof(d_child)) {
                rc = -1;
                break;
            }
            if (copy_recursive(s_child, d_child, true) != 0) {
                rc = -1;
                break;
            }
        }
        closedir(dir);
        return rc;
    }
    return copy_file_bytes(src, dst);
}

void
app_srv_handle_fs_create_directory(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    bool        recursive = params ? csilk_json_as_bool(csilk_json_get(params, "recursive"), true) : true;
    char        abs[PATH_MAX];
    char        err[256] = {0};
    if (app_server_fs_priv_resolve_for_srv(srv, raw, true, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    int rc = recursive ? app_server_fs_priv_mkdir_p(abs) : ((mkdir(abs, 0755) == 0 || errno == EEXIST) ? 0 : -1);
    if (rc != 0) {
        app_srv_send_error_with_id(srv, id_node, -32005, strerror(errno));
        return;
    }
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_handle_fs_create_unique_directory(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    char        base[PATH_MAX];
    char        err[256] = {0};
    if (app_server_fs_priv_resolve_for_srv(srv, raw, true, base, sizeof(base), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    char ws_real[PATH_MAX] = {0};
    pthread_mutex_lock(&srv->state_lock);
    snprintf(ws_real, sizeof(ws_real), "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
    size_t ws_len = strlen(ws_real);
    char   chosen[PATH_MAX];
    bool   created = false;
    for (int i = 0; i < 1000; i++) {
        if (i == 0) {
            snprintf(chosen, sizeof(chosen), "%s", base);
        } else {
            if (snprintf(chosen, sizeof(chosen), "%s-%d", base, i) >= (int)sizeof(chosen)) {
                break;
            }
        }
        if (ws_len == 0 || strncmp(chosen, ws_real, ws_len) != 0 ||
            (chosen[ws_len] != '/' && chosen[ws_len] != '\0')) {
            break;
        }
        if (mkdir(chosen, 0755) == 0) {
            created = true;
            break;
        }
        if (errno != EEXIST) {
            break;
        }
    }
    if (!created) {
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to create unique directory");
        return;
    }
    bool                subs_created = false;
    const csilk_json_t* subs = params ? csilk_json_get_array(params, "subdirectories") : NULL;
    if (subs && csilk_json_is_array(subs)) {
        size_t sn = csilk_json_array_size(subs);
        for (size_t i = 0; i < sn; i++) {
            const char* sub = csilk_json_string_value(csilk_json_array_get(subs, i));
            if (!sub || !sub[0] || strstr(sub, "..") || sub[0] == '/') {
                continue;
            }
            char sp[PATH_MAX];
            if (snprintf(sp, sizeof(sp), "%s/%s", chosen, sub) < (int)sizeof(sp)) {
                if (app_server_fs_priv_mkdir_p(sp) == 0) {
                    subs_created = true;
                }
            }
        }
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "path", chosen);
    csilk_json_add_bool(res, "subdirectoriesCreated", subs_created);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_fs_get_metadata(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    char        abs[PATH_MAX];
    char        err[256] = {0};
    if (app_server_fs_priv_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    struct stat lst, st;
    if (lstat(abs, &lst) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32004, strerror(errno));
        return;
    }
    bool is_link = S_ISLNK(lst.st_mode);
    if (stat(abs, &st) != 0) {
        st = lst;
    }
    int64_t mod_ms = (int64_t)st.st_mtim.tv_sec * 1000LL + (int64_t)(st.st_mtim.tv_nsec / 1000000L);
    int64_t crt_ms = (int64_t)st.st_ctim.tv_sec * 1000LL + (int64_t)(st.st_ctim.tv_nsec / 1000000L);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "isDirectory", S_ISDIR(st.st_mode));
    csilk_json_add_bool(res, "isFile", S_ISREG(st.st_mode));
    csilk_json_add_bool(res, "isSymlink", is_link);
    csilk_json_add_int(res, "createdAtMs", crt_ms);
    csilk_json_add_int(res, "modifiedAtMs", mod_ms);
    if (S_ISREG(st.st_mode)) {
        csilk_json_add_int(res, "sizeBytes", (int64_t)st.st_size);
    } else {
        csilk_json_add_null(res, "sizeBytes");
    }
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_fs_remove(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    bool        recursive = params ? csilk_json_as_bool(csilk_json_get(params, "recursive"), false) : false;
    bool        force = params ? csilk_json_as_bool(csilk_json_get(params, "force"), false) : false;
    char        abs[PATH_MAX];
    char        err[256] = {0};
    if (app_server_fs_priv_resolve_for_srv(srv, raw, true, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    pthread_mutex_lock(&srv->state_lock);
    bool is_ws_root = (strcmp(abs, srv->workspace_root) == 0);
    pthread_mutex_unlock(&srv->state_lock);
    if (is_ws_root || app_server_fs_priv_is_protected(abs)) {
        app_srv_send_error_with_id(srv, id_node, -32003, "refusing to remove workspace root or protected path");
        return;
    }
    if (remove_recursive(abs, recursive, force) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32005, strerror(errno));
        return;
    }
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_handle_fs_copy(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* src_raw = params ? csilk_json_get_string(params, "sourcePath") : NULL;
    const char* dst_raw = params ? csilk_json_get_string(params, "destinationPath") : NULL;
    bool        recursive = params ? csilk_json_as_bool(csilk_json_get(params, "recursive"), false) : false;
    char        src[PATH_MAX], dst[PATH_MAX], err[256] = {0};
    if (app_server_fs_priv_resolve_for_srv(srv, src_raw, false, src, sizeof(src), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    if (app_server_fs_priv_resolve_for_srv(srv, dst_raw, true, dst, sizeof(dst), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    if (copy_recursive(src, dst, recursive) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32005, strerror(errno));
        return;
    }
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}
