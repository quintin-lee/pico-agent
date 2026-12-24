#include "cli/app_server/app_server_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/inotify.h>
#endif

#define APP_FS_MAX_FILE_BYTES (16 * 1024 * 1024)

static char*
b64_encode(const unsigned char* src, size_t len)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t            out_len = ((len + 2) / 3) * 4;
    char*             out = (char*)malloc(out_len + 1);
    if (!out) {
        return NULL;
    }
    size_t i = 0, j = 0;
    while (i < len) {
        unsigned a = src[i++];
        unsigned b = (i < len) ? src[i++] : 0;
        unsigned c = (i < len) ? src[i++] : 0;
        unsigned triple = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(triple >> 18) & 0x3F];
        out[j++] = tbl[(triple >> 12) & 0x3F];
        out[j++] = (i - 1 > len) ? '=' : tbl[(triple >> 6) & 0x3F];
        out[j++] = (i > len) ? '=' : tbl[triple & 0x3F];
    }
    /* Fix exact padding */
    size_t rem = len % 3;
    if (rem == 1) {
        out[out_len - 2] = '=';
        out[out_len - 1] = '=';
    } else if (rem == 2) {
        out[out_len - 1] = '=';
    }
    out[out_len] = '\0';
    return out;
}

static int
b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static unsigned char*
b64_decode(const char* src, size_t* out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!src) {
        return NULL;
    }
    size_t slen = strlen(src);
    if (slen == 0) {
        unsigned char* empty = (unsigned char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (slen > ((APP_FS_MAX_FILE_BYTES / 3) + 4) * 4) {
        return NULL;
    }
    unsigned char* out = (unsigned char*)malloc((slen / 4) * 3 + 4);
    if (!out) {
        return NULL;
    }
    int    vals[4];
    size_t vi = 0;
    size_t pos = 0;
    int    pads = 0;
    for (size_t i = 0; i < slen; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        if (ch == '=') {
            vals[vi++] = 0;
            pads++;
        } else {
            int v = b64_val(ch);
            if (v < 0) {
                free(out);
                return NULL;
            }
            vals[vi++] = v;
        }
        if (vi == 4) {
            unsigned triple = ((unsigned)vals[0] << 18) | ((unsigned)vals[1] << 12) |
                              ((unsigned)vals[2] << 6) | (unsigned)vals[3];
            out[pos++] = (unsigned char)((triple >> 16) & 0xFF);
            if (pads < 2) out[pos++] = (unsigned char)((triple >> 8) & 0xFF);
            if (pads < 1) out[pos++] = (unsigned char)(triple & 0xFF);
            vi = 0;
            pads = 0;
        }
    }
    if (vi != 0) {
        free(out);
        return NULL;
    }
    if (out_len) {
        *out_len = pos;
    }
    return out;
}

static bool
fs_path_is_protected(const char* abs_path)
{
    if (!abs_path) {
        return true;
    }
    static const char* const k_prot[] = {
        "/.git/hooks", "/.git/config", "/.pico-agent", "/.codex", "/.agents", NULL
    };
    for (int i = 0; k_prot[i]; i++) {
        const char* m = strstr(abs_path, k_prot[i]);
        if (m) {
            char next = m[strlen(k_prot[i])];
            if (next == '\0' || next == '/') {
                return true;
            }
        }
    }
    return false;
}

static int
fs_resolve_for_srv(app_server_t* srv,
                   const char*   raw_path,
                   bool          for_write,
                   char*         out_abs,
                   size_t        out_cap,
                   char*         err_buf,
                   size_t        err_cap)
{
    if (!raw_path || !raw_path[0]) {
        snprintf(err_buf, err_cap, "path is required");
        return -1;
    }
    pthread_mutex_lock(&srv->state_lock);
    char              ws[PATH_MAX];
    char              extras[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    const char*       extra_ptrs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t            extra_n = srv->extra_writable_dir_count;
    ai_sandbox_mode_t sb = srv->sandbox;
    snprintf(ws, sizeof(ws), "%s", srv->workspace_root);
    for (size_t i = 0; i < extra_n; i++) {
        snprintf(extras[i], PATH_MAX, "%s", srv->extra_writable_dirs[i]);
        extra_ptrs[i] = extras[i];
    }
    pthread_mutex_unlock(&srv->state_lock);

    if (for_write && sb == AI_SANDBOX_READ_ONLY) {
        snprintf(err_buf, err_cap, "filesystem writes blocked in read-only sandbox");
        return -1;
    }
    bool allow_outside = (sb == AI_SANDBOX_DANGER_FULL_ACCESS);
    int  rc = coding_resolve_path_ex(ws,
                                    extra_ptrs,
                                    extra_n,
                                    raw_path,
                                    for_write,
                                    allow_outside,
                                    for_write,
                                    out_abs,
                                    out_cap,
                                    err_buf,
                                    err_cap);
    if (rc != 0) {
        return -1;
    }
    if (for_write && sb != AI_SANDBOX_DANGER_FULL_ACCESS && fs_path_is_protected(out_abs)) {
        snprintf(err_buf, err_cap, "write to protected path is forbidden");
        return -1;
    }
    return 0;
}

static int
mkdir_p(const char* path)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int
remove_recursive(const char* path, bool recursive, bool force)
{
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
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(in_fd, &st) != 0) {
        close(in_fd);
        return -1;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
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
    struct stat st;
    if (stat(src, &st) != 0) {
        return -1;
    }
    if (S_ISDIR(st.st_mode)) {
        if (!recursive) {
            errno = EISDIR;
            return -1;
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
app_srv_handle_fs_read_file(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    char        abs[PATH_MAX];
    char        err[256] = {0};
    if (fs_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    struct stat st;
    if (stat(abs, &st) != 0 || !S_ISREG(st.st_mode)) {
        app_srv_send_error_with_id(srv, id_node, -32004, "file not found");
        return;
    }
    if ((size_t)st.st_size > APP_FS_MAX_FILE_BYTES) {
        app_srv_send_error_with_id(srv, id_node, -32005, "file exceeds maximum size limit (16 MB)");
        return;
    }
    FILE* fp = fopen(abs, "rb");
    if (!fp) {
        app_srv_send_error_with_id(srv, id_node, -32004, strerror(errno));
        return;
    }
    size_t         sz = (size_t)st.st_size;
    unsigned char* buf = (unsigned char*)malloc(sz > 0 ? sz : 1);
    if (!buf) {
        fclose(fp);
        app_srv_send_error_with_id(srv, id_node, -32000, "out of memory");
        return;
    }
    size_t got = (sz > 0) ? fread(buf, 1, sz, fp) : 0;
    fclose(fp);
    char* b64 = b64_encode(buf, got);
    free(buf);
    if (!b64) {
        app_srv_send_error_with_id(srv, id_node, -32000, "base64 encode failed");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "dataBase64", b64);
    free(b64);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_fs_write_file(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    const char* b64 = params ? csilk_json_get_string(params, "dataBase64") : NULL;
    if (!raw || !b64) {
        app_srv_send_error_with_id(srv, id_node, -32602, "path and dataBase64 are required");
        return;
    }
    char abs[PATH_MAX];
    char err[256] = {0};
    if (fs_resolve_for_srv(srv, raw, true, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    size_t         dlen = 0;
    unsigned char* data = b64_decode(b64, &dlen);
    if (!data) {
        app_srv_send_error_with_id(srv, id_node, -32602, "invalid dataBase64 payload");
        return;
    }
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", abs);
    char* slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        (void)mkdir_p(parent);
    }
    char tmp[PATH_MAX + 32];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", abs, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        free(data);
        app_srv_send_error_with_id(srv, id_node, -32005, strerror(errno));
        return;
    }
    size_t off = 0;
    int    wrc = 0;
    while (off < dlen) {
        ssize_t w = write(fd, data + off, dlen - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            wrc = -1;
            break;
        }
        off += (size_t)w;
    }
    free(data);
    if (close(fd) != 0) wrc = -1;
    if (wrc != 0 || rename(tmp, abs) != 0) {
        (void)unlink(tmp);
        app_srv_send_error_with_id(srv, id_node, -32005, "failed to write file");
        return;
    }
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

void
app_srv_handle_fs_read_directory(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    char        abs[PATH_MAX];
    char        err[256] = {0};
    if (fs_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    DIR* dir = opendir(abs);
    if (!dir) {
        app_srv_send_error_with_id(srv, id_node, -32004, strerror(errno));
        return;
    }
    csilk_json_t*  entries = csilk_json_array();
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", abs, ent->d_name) >= (int)sizeof(child)) {
            continue;
        }
        struct stat st;
        bool is_dir = false, is_file = false;
        if (stat(child, &st) == 0) {
            is_dir = S_ISDIR(st.st_mode);
            is_file = S_ISREG(st.st_mode);
        }
        csilk_json_t* eo = csilk_json_object();
        csilk_json_add_string(eo, "fileName", ent->d_name);
        csilk_json_add_bool(eo, "isDirectory", is_dir);
        csilk_json_add_bool(eo, "isFile", is_file);
        csilk_json_array_append(entries, eo);
    }
    closedir(dir);
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "entries", entries);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_fs_create_directory(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    bool        recursive = params ? csilk_json_as_bool(csilk_json_get(params, "recursive"), true) : true;
    char        abs[PATH_MAX];
    char        err[256] = {0};
    if (fs_resolve_for_srv(srv, raw, true, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    int rc = recursive ? mkdir_p(abs) : ((mkdir(abs, 0755) == 0 || errno == EEXIST) ? 0 : -1);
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
    if (fs_resolve_for_srv(srv, raw, true, base, sizeof(base), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    char chosen[PATH_MAX];
    bool created = false;
    for (int i = 0; i < 1000; i++) {
        if (i == 0) {
            snprintf(chosen, sizeof(chosen), "%s", base);
        } else {
            if (snprintf(chosen, sizeof(chosen), "%s-%d", base, i) >= (int)sizeof(chosen)) {
                break;
            }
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
                if (mkdir_p(sp) == 0) {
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
    if (fs_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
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
    if (fs_resolve_for_srv(srv, raw, true, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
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
    if (fs_resolve_for_srv(srv, src_raw, false, src, sizeof(src), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    if (fs_resolve_for_srv(srv, dst_raw, true, dst, sizeof(dst), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    if (copy_recursive(src, dst, recursive) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32005, strerror(errno));
        return;
    }
    app_srv_send_result_with_id(srv, id_node, csilk_json_object());
}

#ifdef __linux__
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
            char wid[128] = {0};
            char base[PATH_MAX] = {0};
            pthread_mutex_lock(&srv->state_lock);
            for (int i = 0; i < 32; i++) {
                if (srv->fs_watches[i].active && srv->fs_watches[i].wd == ev.wd) {
                    snprintf(wid, sizeof(wid), "%s", srv->fs_watches[i].watch_id);
                    snprintf(base, sizeof(base), "%s", srv->fs_watches[i].path);
                    break;
                }
            }
            pthread_mutex_unlock(&srv->state_lock);
            if (!wid[0]) {
                continue;
            }
            char changed[PATH_MAX + 256];
            if (ev.len > 0) {
                const char* nm = (const char*)(buf + (off - ev.len));
                snprintf(changed, sizeof(changed), "%s/%s", base, nm);
            } else {
                snprintf(changed, sizeof(changed), "%s", base);
            }
            csilk_json_t* notif = csilk_json_object();
            csilk_json_add_string(notif, "watchId", wid);
            csilk_json_t* arr = csilk_json_array();
            csilk_json_array_append(arr, csilk_json_string_new(changed));
            csilk_json_add_array(notif, "changedPaths", arr);
            app_srv_send_notification(srv, "fs/changed", notif);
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
    if (fs_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
#ifdef __linux__
    pthread_mutex_lock(&srv->state_lock);
    if (srv->fs_inotify_fd <= 0 && !srv->fs_watch_thread_started) {
        srv->fs_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (srv->fs_inotify_fd < 0) {
            pthread_mutex_unlock(&srv->state_lock);
            app_srv_send_error_with_id(srv, id_node, -32005, "inotify_init1 failed");
            return;
        }
        srv->fs_watch_stop = false;
        if (pthread_create(&srv->fs_watch_thread, NULL, fs_watch_thread_main, srv) == 0) {
            srv->fs_watch_thread_started = true;
        }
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
            if (srv->fs_inotify_fd >= 0) {
                (void)inotify_rm_watch(srv->fs_inotify_fd, srv->fs_watches[i].wd);
            }
            srv->fs_watches[i].active = false;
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
    if (ifd > 0) {
        close(ifd);
    }
    srv->fs_inotify_fd = -1;
    memset(srv->fs_watches, 0, sizeof(srv->fs_watches));
    pthread_mutex_unlock(&srv->state_lock);
#else
    (void)srv;
#endif
}
