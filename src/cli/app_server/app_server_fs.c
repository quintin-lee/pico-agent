#include "cli/app_server/app_server_fs_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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
    if (slen > ((APP_SRV_FS_MAX_FILE_BYTES / 3) + 4) * 4) {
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

bool
app_server_fs_priv_is_protected(const char* abs_path)
{
    if (!abs_path) {
        return true;
    }
    static const char* const k_prot[] = {
        "/.git", "/.git/hooks", "/.git/config", "/.pico-agent", "/.codex", "/.agents", NULL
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

static bool
fs_path_is_protected(const char* abs_path)
{
    return app_server_fs_priv_is_protected(abs_path);
}

int
app_server_fs_priv_resolve_for_srv(app_server_t* srv,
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
                                    allow_outside,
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

int
app_server_fs_priv_mkdir_p(const char* path)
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

void
app_srv_handle_fs_read_file(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* raw = params ? csilk_json_get_string(params, "path") : NULL;
    char        abs[PATH_MAX];
    char        err[256] = {0};
    if (app_server_fs_priv_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32003, err);
        return;
    }
    struct stat st;
    if (stat(abs, &st) != 0 || !S_ISREG(st.st_mode)) {
        app_srv_send_error_with_id(srv, id_node, -32004, "file not found");
        return;
    }
    if ((size_t)st.st_size > APP_SRV_FS_MAX_FILE_BYTES) {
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
    if (app_server_fs_priv_resolve_for_srv(srv, raw, true, abs, sizeof(abs), err, sizeof(err)) != 0) {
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
        (void)app_server_fs_priv_mkdir_p(parent);
    }
    char tmp[PATH_MAX + 32];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", abs) >= (int)sizeof(tmp)) {
        free(data);
        app_srv_send_error_with_id(srv, id_node, -32005, "path too long");
        return;
    }
    int fd = mkstemp(tmp);
    if (fd < 0) {
        free(data);
        app_srv_send_error_with_id(srv, id_node, -32005, strerror(errno));
        return;
    }
    (void)fchmod(fd, 0644);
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
    if (app_server_fs_priv_resolve_for_srv(srv, raw, false, abs, sizeof(abs), err, sizeof(err)) != 0) {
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
