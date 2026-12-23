#include "cli/coding_session.h"

#include "application/ai/config_provider.h"
#include "common/db.h"
#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PICO_UNDO_FILE_MAX_BYTES (8 * 1024 * 1024)
#define PICO_AT_FILE_MAX_BYTES   12288
#define PICO_AT_TOTAL_MAX_BYTES  24576
#define PICO_OSC52_MAX_BYTES     65536

/* -------------------------------------------------------------------------- */
/* Internal helpers                                                           */
/* -------------------------------------------------------------------------- */

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} cs_buf_t;

static void
cs_buf_append_n(cs_buf_t* b, const char* s, size_t n)
{
    if (!b || !s || n == 0) {
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t ncap = (b->cap == 0) ? 1024 : b->cap * 2;
        while (ncap < b->len + n + 1) {
            ncap *= 2;
        }
        char* nb = (char*)realloc(b->data, ncap);
        if (!nb) {
            return;
        }
        b->data = nb;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void
cs_buf_append(cs_buf_t* b, const char* s)
{
    if (s) {
        cs_buf_append_n(b, s, strlen(s));
    }
}

static int
ensure_dir_recursive(const char* dir_path, mode_t mode)
{
    if (!dir_path || !dir_path[0]) {
        return -1;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", dir_path) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int
write_file_atomic_mode(const char* path, const char* data, size_t len, mode_t mode)
{
    char tmp_path[PATH_MAX];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.pico-tmp-XXXXXX", path) >= (int)sizeof(tmp_path)) {
        return -1;
    }
    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlink(tmp_path);
            return -1;
        }
        off += (size_t)w;
    }
    (void)fchmod(fd, mode);
    (void)fsync(fd);
    if (close(fd) != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    /* fsync parent directory for rename durability */
    char dir_buf[PATH_MAX];
    snprintf(dir_buf, sizeof(dir_buf), "%s", path);
    char* sl = strrchr(dir_buf, '/');
    if (sl) {
        if (sl == dir_buf) {
            dir_buf[1] = '\0';
        } else {
            *sl = '\0';
        }
        int dfd = open(dir_buf, O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) {
            (void)fsync(dfd);
            close(dfd);
        }
    }
    return 0;
}

static char*
read_file_limited(const char* path, size_t max_bytes, size_t* out_len, bool* out_truncated)
{
    if (out_len) {
        *out_len = 0;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode)) {
        fclose(fp);
        return NULL;
    }
    size_t fsize = (st.st_size > 0) ? (size_t)st.st_size : 0;
    size_t to_read = fsize;
    if (max_bytes > 0 && to_read > max_bytes) {
        to_read = max_bytes;
        if (out_truncated) {
            *out_truncated = true;
        }
    }
    char* buf = (char*)malloc(to_read + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = (to_read > 0) ? fread(buf, 1, to_read, fp) : 0;
    fclose(fp);
    buf[got] = '\0';
    if (out_len) {
        *out_len = got;
    }
    return buf;
}

static bool
get_session_dir(char* out, size_t cap)
{
    const char* env_dir = getenv("PICO_AGENT_SESSION_DIR");
    if (env_dir && env_dir[0]) {
        return snprintf(out, cap, "%s", env_dir) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent/sessions", home) < (int)cap;
    }
    return snprintf(out, cap, "/tmp/pico-agent-sessions") < (int)cap;
}

static bool
is_safe_session_id(const char* id)
{
    if (!id || !id[0]) {
        return false;
    }
    for (const char* p = id; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

static const char*
strcasestr_local(const char* hay, const char* needle)
{
    if (!hay || !needle) {
        return NULL;
    }
    if (!needle[0]) {
        return hay;
    }
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return p;
        }
    }
    return NULL;
}

static bool
should_skip_scan_dir(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0 ||
           strcmp(name, "build") == 0 || strcmp(name, "target") == 0 ||
           strcmp(name, ".cache") == 0 || strcmp(name, "dist") == 0;
}

static const char*
rel_from_root(const char* root_real, const char* full)
{
    size_t rlen = strlen(root_real);
    if (strncmp(full, root_real, rlen) == 0) {
        if (full[rlen] == '/') {
            return full + rlen + 1;
        }
        if (full[rlen] == '\0') {
            return ".";
        }
    }
    return full;
}

/* -------------------------------------------------------------------------- */
/* Session persistence                                                        */
/* -------------------------------------------------------------------------- */

void
pico_cli_session_generate_id(char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    static unsigned s_seq = 0;
    s_seq++;
    time_t    now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    unsigned suffix = (((unsigned)getpid() * 2654435761u) ^ (s_seq * 1013904223u) ^
                       (unsigned)now) & 0xFFFFu;
    snprintf(out,
             cap,
             "%04d%02d%02d-%02d%02d%02d-%04x",
             tmv.tm_year + 1900,
             tmv.tm_mon + 1,
             tmv.tm_mday,
             tmv.tm_hour,
             tmv.tm_min,
             tmv.tm_sec,
             suffix);
}

static void
derive_session_title(const csilk_json_t* history, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!history || !csilk_json_is_array(history)) {
        return;
    }
    size_t n = csilk_json_array_size(history);
    for (size_t i = 0; i < n; i++) {
        csilk_json_t* m = csilk_json_array_get(history, i);
        const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*   content = m ? csilk_json_get_string(m, "content") : NULL;
        if (m && csilk_json_get_object(m, "pico_compact") != NULL) {
            continue;
        }
        if (content && strncmp(content, "[Compacted conversation summary", 31) == 0) {
            continue;
        }
        if (role && strcmp(role, "user") == 0 && content && content[0]) {
            size_t pos = 0;
            for (const char* p = content; *p && pos + 1 < cap; p++) {
                if (*p == '\n' || *p == '\r' || *p == '\t') {
                    if (pos > 0 && out[pos - 1] != ' ') {
                        out[pos++] = ' ';
                    }
                } else {
                    out[pos++] = *p;
                }
            }
            out[pos] = '\0';
            break;
        }
    }
}

static csilk_json_t*
clone_json_array_mutable(const csilk_json_t* arr)
{
    csilk_json_t* out = csilk_json_array();
    if (!arr || !csilk_json_is_array(arr)) {
        return out;
    }
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(arr, i);
        if (!item) {
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(item);
        if (!cp) {
            size_t sl = 0;
            char*  ss = csilk_json_serialize(item, &sl);
            if (ss) {
                cp = csilk_json_parse(ss);
                free(ss);
            }
        }
        if (cp) {
            csilk_json_array_append(out, cp);
        }
    }
    return out;
}

int
pico_cli_session_save(const pico_cli_session_meta_t* meta, const csilk_json_t* history)
{
    if (!meta || !is_safe_session_id(meta->id)) {
        return -1;
    }
    char dir[PATH_MAX];
    if (!get_session_dir(dir, sizeof(dir))) {
        return -1;
    }
    if (ensure_dir_recursive(dir, 0700) != 0) {
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s.json", dir, meta->id) >= (int)sizeof(path)) {
        return -1;
    }

    char title_buf[128];
    if (meta->title[0]) {
        snprintf(title_buf, sizeof(title_buf), "%s", meta->title);
    } else {
        derive_session_title(history, title_buf, sizeof(title_buf));
    }

    int msg_count = 0;
    if (history && csilk_json_is_array(history)) {
        msg_count = (int)csilk_json_array_size(history);
    }

    char git_branch_buf[128] = {0};
    char git_commit_buf[48] = {0};
    if (meta->git_branch[0]) {
        snprintf(git_branch_buf, sizeof(git_branch_buf), "%s", meta->git_branch);
    } else if (meta->workspace_root[0]) {
        pico_cli_git_summary(meta->workspace_root, git_branch_buf, sizeof(git_branch_buf), NULL);
    }
    if (meta->git_commit[0]) {
        snprintf(git_commit_buf, sizeof(git_commit_buf), "%s", meta->git_commit);
    } else if (meta->workspace_root[0]) {
        pico_cli_git_head_short(meta->workspace_root, git_commit_buf, sizeof(git_commit_buf));
    }

    csilk_json_t* root = csilk_json_object();
    csilk_json_add_string(root, "id", meta->id);
    csilk_json_add_string(root, "title", title_buf);
    csilk_json_add_string(root, "workspace_root", meta->workspace_root);
    csilk_json_add_string(root, "provider", meta->provider);
    csilk_json_add_string(root, "model", meta->model);
    if (meta->reasoning_effort[0]) {
        csilk_json_add_string(root, "reasoning_effort", meta->reasoning_effort);
    }
    if (git_branch_buf[0]) {
        csilk_json_add_string(root, "git_branch", git_branch_buf);
    }
    if (git_commit_buf[0]) {
        csilk_json_add_string(root, "git_commit", git_commit_buf);
    }
    if (meta->forked_from[0]) {
        csilk_json_add_string(root, "forked_from", meta->forked_from);
    }
    csilk_json_add_string(root, "sandbox", ai_sandbox_mode_to_string(meta->sandbox));
    csilk_json_add_string(root, "approval", ai_approval_policy_to_string(meta->approval));
    struct timespec now_ts = {0};
    clock_gettime(CLOCK_REALTIME, &now_ts);
    int64_t now_sec = (int64_t)now_ts.tv_sec;
    int64_t now_ms = now_sec * 1000LL + (int64_t)(now_ts.tv_nsec / 1000000L);
    int64_t ts = meta->updated_at > 0 ? meta->updated_at : now_sec;
    int64_t ts_ms = meta->updated_at_ms;
    if (ts_ms <= 0) {
        if (ts == now_sec) {
            ts_ms = now_ms;
        } else if (ts == now_sec - 1) {
            ts_ms = ts * 1000LL + 999LL;
        } else {
            ts_ms = ts * 1000LL;
        }
    }
    int64_t cts = meta->created_at > 0 ? meta->created_at : ts;
    csilk_json_add_number(root, "created_at", (double)cts);
    csilk_json_add_number(root, "updated_at", (double)ts);
    csilk_json_add_number(root, "updated_at_ms", (double)ts_ms);
    csilk_json_add_number(root, "message_count", (double)msg_count);
    csilk_json_add_number(root, "total_tokens", (double)meta->total_tokens);
    csilk_json_add_number(root, "compact_count", (double)meta->compact_count);
    csilk_json_add_number(root, "last_prompt_tokens", (double)meta->last_prompt_tokens);
    csilk_json_add_number(root, "total_cost", meta->total_cost);
    csilk_json_t* hcopy = clone_json_array_mutable(history);
    csilk_json_add_array(root, "messages", hcopy);

    size_t len = 0;
    char*  json = csilk_json_serialize(root, &len);
    csilk_json_free(root);
    if (!json) {
        return -1;
    }

    char lock_path[PATH_MAX + 8];
    int  lfd = -1;
    if (snprintf(lock_path, sizeof(lock_path), "%s.lock", path) < (int)sizeof(lock_path)) {
        lfd = open(lock_path, O_CREAT | O_RDWR, 0600);
        if (lfd >= 0) {
            (void)flock(lfd, LOCK_EX);
        }
    }
    int rc = write_file_atomic_mode(path, json, len, 0600);
    if (lfd >= 0) {
        (void)flock(lfd, LOCK_UN);
        close(lfd);
        (void)unlink(lock_path);
    }
    free(json);
    if (rc == 0) {
        csilk_json_t* ev = csilk_json_object();
        csilk_json_add_string(ev, "id", meta->id);
        csilk_json_add_string(ev, "title", title_buf);
        csilk_json_add_number(ev, "message_count", (double)msg_count);
        csilk_json_add_number(ev, "total_tokens", (double)meta->total_tokens);
        csilk_json_add_number(ev, "total_cost", meta->total_cost);
        (void)pico_cli_rollout_append(meta->id, "session_saved", ev);
        csilk_json_free(ev);
    }
    return rc;
}

int
pico_cli_rollout_append(const char*         session_id,
                        const char*         event_type,
                        const csilk_json_t* payload)
{
    if (!session_id || !is_safe_session_id(session_id) || !event_type || !event_type[0]) {
        return -1;
    }
    char dir[PATH_MAX];
    if (!get_session_dir(dir, sizeof(dir))) {
        return -1;
    }
    if (ensure_dir_recursive(dir, 0700) != 0) {
        return -1;
    }
    char path[PATH_MAX + 32];
    if (snprintf(path, sizeof(path), "%s/%s.rollout.jsonl", dir, session_id) >= (int)sizeof(path)) {
        return -1;
    }
    csilk_json_t* rec = csilk_json_object();
    csilk_json_add_number(rec, "ts", (double)time(NULL));
    csilk_json_add_string(rec, "type", event_type);
    if (payload) {
        csilk_json_add_object(rec, "payload", csilk_json_copy((csilk_json_t*)payload));
    }
    size_t jlen = 0;
    char*  json = csilk_json_serialize(rec, &jlen);
    csilk_json_free(rec);
    if (!json || jlen == 0) {
        free(json);
        return -1;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        free(json);
        return -1;
    }
    (void)flock(fd, LOCK_EX);
    ssize_t w1 = write(fd, json, jlen);
    ssize_t w2 = write(fd, "\n", 1);
    (void)flock(fd, LOCK_UN);
    close(fd);
    free(json);
    return (w1 == (ssize_t)jlen && w2 == 1) ? 0 : -1;
}

static void
parse_session_meta(const csilk_json_t* root, pico_cli_session_meta_t* out_meta)
{
    memset(out_meta, 0, sizeof(*out_meta));
    const char* s = NULL;
    if ((s = csilk_json_get_string(root, "id")) != NULL) {
        snprintf(out_meta->id, sizeof(out_meta->id), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "title")) != NULL) {
        snprintf(out_meta->title, sizeof(out_meta->title), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "workspace_root")) != NULL) {
        snprintf(out_meta->workspace_root, sizeof(out_meta->workspace_root), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "provider")) != NULL) {
        snprintf(out_meta->provider, sizeof(out_meta->provider), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "model")) != NULL) {
        snprintf(out_meta->model, sizeof(out_meta->model), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "reasoning_effort")) != NULL) {
        snprintf(out_meta->reasoning_effort, sizeof(out_meta->reasoning_effort), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "git_branch")) != NULL) {
        snprintf(out_meta->git_branch, sizeof(out_meta->git_branch), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "git_commit")) != NULL) {
        snprintf(out_meta->git_commit, sizeof(out_meta->git_commit), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "forked_from")) != NULL) {
        snprintf(out_meta->forked_from, sizeof(out_meta->forked_from), "%s", s);
    }
    s = csilk_json_get_string(root, "sandbox");
    out_meta->sandbox = s ? ai_sandbox_mode_from_string(s) : AI_SANDBOX_WORKSPACE_WRITE;
    s = csilk_json_get_string(root, "approval");
    out_meta->approval = s ? ai_approval_policy_from_string(s) : AI_APPROVAL_ON_REQUEST;
    out_meta->updated_at = db_get_int(root, "updated_at");
    out_meta->updated_at_ms = db_get_int(root, "updated_at_ms");
    out_meta->created_at = db_get_int(root, "created_at");
    if (out_meta->created_at <= 0) {
        out_meta->created_at = out_meta->updated_at;
    }
    out_meta->message_count = (int)db_get_int(root, "message_count");
    out_meta->total_tokens = (int)db_get_int(root, "total_tokens");
    out_meta->compact_count = (int)db_get_int(root, "compact_count");
    out_meta->last_prompt_tokens = (int)db_get_int(root, "last_prompt_tokens");
    csilk_json_t* cost_v = csilk_json_get(root, "total_cost");
    out_meta->total_cost = (cost_v && csilk_json_is_number(cost_v)) ? csilk_json_number_value(cost_v) : 0.0;
}

static int
resolve_session_file(const char* id_or_prefix, char* out_path, size_t cap)
{
    if (!id_or_prefix || !id_or_prefix[0] || !is_safe_session_id(id_or_prefix)) {
        return -1;
    }
    char dir[PATH_MAX];
    if (!get_session_dir(dir, sizeof(dir))) {
        return -1;
    }
    char exact[PATH_MAX];
    if (snprintf(exact, sizeof(exact), "%s/%s.json", dir, id_or_prefix) < (int)sizeof(exact) &&
        access(exact, R_OK) == 0) {
        return snprintf(out_path, cap, "%s", exact) < (int)cap ? 0 : -1;
    }
    DIR* d = opendir(dir);
    if (!d) {
        return -1;
    }
    size_t plen = strlen(id_or_prefix);
    int    matches = 0;
    char   best[PATH_MAX] = {0};
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 5 || strcmp(ent->d_name + nlen - 5, ".json") != 0) {
            continue;
        }
        size_t idlen = nlen - 5;
        if (idlen >= plen && strncmp(ent->d_name, id_or_prefix, plen) == 0) {
            matches++;
            if (snprintf(best, sizeof(best), "%s/%s", dir, ent->d_name) >= (int)sizeof(best)) {
                best[0] = '\0';
            }
        }
    }
    closedir(d);
    if (matches == 1 && best[0]) {
        return snprintf(out_path, cap, "%s", best) < (int)cap ? 0 : -1;
    }
    return -1;
}

int
pico_cli_session_load(const char*              id_or_prefix,
                      pico_cli_session_meta_t* out_meta,
                      csilk_json_t**           out_history)
{
    char path[PATH_MAX];
    if (resolve_session_file(id_or_prefix, path, sizeof(path)) != 0) {
        return -1;
    }
    size_t len = 0;
    char*  raw = read_file_limited(path, 16 * 1024 * 1024, &len, NULL);
    if (!raw) {
        return -1;
    }
    csilk_json_t* root = csilk_json_parse(raw);
    free(raw);
    if (!root || !csilk_json_is_object(root)) {
        csilk_json_free(root);
        return -1;
    }
    if (out_meta) {
        parse_session_meta(root, out_meta);
    }
    if (out_history) {
        csilk_json_t* msgs = csilk_json_get(root, "messages");
        *out_history = clone_json_array_mutable(msgs);
    }
    csilk_json_free(root);
    return 0;
}

int
pico_cli_session_fork(const char*              src_id_or_prefix,
                      pico_cli_session_meta_t* out_meta,
                      csilk_json_t**           out_history)
{
    pico_cli_session_meta_t meta;
    csilk_json_t*           hist = NULL;
    if (pico_cli_session_load(src_id_or_prefix, &meta, &hist) != 0 || !hist) {
        csilk_json_free(hist);
        return -1;
    }
    char src_id_copy[64];
    snprintf(src_id_copy, sizeof(src_id_copy), "%s", meta.id);
    pico_cli_session_generate_id(meta.id, sizeof(meta.id));
    snprintf(meta.forked_from, sizeof(meta.forked_from), "%s", src_id_copy);
    meta.updated_at = (int64_t)time(NULL);
    meta.updated_at_ms = 0;
    meta.created_at = meta.updated_at;
    int rc = pico_cli_session_save(&meta, hist);
    if (rc != 0) {
        csilk_json_free(hist);
        return -1;
    }
    if (out_meta) {
        *out_meta = meta;
    }
    if (out_history) {
        *out_history = hist;
    } else {
        csilk_json_free(hist);
    }
    return 0;
}

int
pico_cli_session_delete(const char* id_or_prefix)
{
    char path[PATH_MAX];
    if (resolve_session_file(id_or_prefix, path, sizeof(path)) != 0) {
        return -1;
    }
    return unlink(path) == 0 ? 0 : -1;
}

int
pico_cli_session_rename(const char* id_or_prefix, const char* new_title)
{
    if (!new_title || !new_title[0]) {
        return -1;
    }
    pico_cli_session_meta_t meta;
    csilk_json_t*           hist = NULL;
    if (pico_cli_session_load(id_or_prefix, &meta, &hist) != 0 || !hist) {
        csilk_json_free(hist);
        return -1;
    }
    snprintf(meta.title, sizeof(meta.title), "%s", new_title);
    meta.updated_at = (int64_t)time(NULL);
    meta.updated_at_ms = 0;
    int rc = pico_cli_session_save(&meta, hist);
    csilk_json_free(hist);
    return rc;
}

int
pico_cli_compact_history(csilk_json_t** history_ptr,
                         const char*    focus,
                         const char*    provider,
                         const char*    model,
                         bool           use_llm,
                         bool*          out_used_llm)
{
    if (out_used_llm) {
        *out_used_llm = false;
    }
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    opts.focus = focus;
    opts.provider = provider;
    opts.model = model;
    opts.keep_min_messages = 4;
    opts.allow_llm = use_llm;
    opts.run_hooks = false;

    coding_compact_result_t res;
    int                     rc = coding_compact_history(history_ptr, &opts, &res);
    if (out_used_llm && res.strategy == CODING_COMPACT_STRATEGY_LLM) {
        *out_used_llm = true;
    }
    coding_compact_result_free(&res);
    return rc;
}

typedef struct {
    pico_cli_session_meta_t meta;
    int64_t                 mtime_ns;
} session_list_entry_t;

static int
cmp_session_entry_desc(const void* a, const void* b)
{
    const session_list_entry_t* sa = (const session_list_entry_t*)a;
    const session_list_entry_t* sb = (const session_list_entry_t*)b;
    if (sa->meta.updated_at != sb->meta.updated_at) {
        return (sb->meta.updated_at > sa->meta.updated_at) ? 1 : -1;
    }
    if (sa->meta.updated_at_ms != sb->meta.updated_at_ms) {
        return (sb->meta.updated_at_ms > sa->meta.updated_at_ms) ? 1 : -1;
    }
    if (sa->mtime_ns != sb->mtime_ns) {
        return (sb->mtime_ns > sa->mtime_ns) ? 1 : -1;
    }
    return strcmp(sb->meta.id, sa->meta.id);
}

int
pico_cli_session_list(const char*              workspace_root_filter,
                      pico_cli_session_meta_t* out_items,
                      size_t                   max_items)
{
    if (!out_items || max_items == 0) {
        return 0;
    }
    char dir[PATH_MAX];
    if (!get_session_dir(dir, sizeof(dir))) {
        return 0;
    }
    DIR* d = opendir(dir);
    if (!d) {
        return 0;
    }

    size_t                all_cap = 32;
    size_t                all_cnt = 0;
    session_list_entry_t* all =
        (session_list_entry_t*)calloc(all_cap, sizeof(session_list_entry_t));
    if (!all) {
        closedir(d);
        return 0;
    }

    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 5 || strcmp(ent->d_name + nlen - 5, ".json") != 0) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat fst;
        int64_t     mtime_ns = 0;
        if (stat(full, &fst) == 0) {
            mtime_ns = (int64_t)fst.st_mtim.tv_sec * 1000000000LL + (int64_t)fst.st_mtim.tv_nsec;
        }
        size_t raw_len = 0;
        char*  raw = read_file_limited(full, 16 * 1024 * 1024, &raw_len, NULL);
        if (!raw) {
            continue;
        }
        csilk_json_t* root = csilk_json_parse(raw);
        free(raw);
        if (!root || !csilk_json_is_object(root)) {
            csilk_json_free(root);
            continue;
        }
        pico_cli_session_meta_t meta;
        parse_session_meta(root, &meta);
        csilk_json_free(root);
        if (!meta.id[0]) {
            continue;
        }
        if (workspace_root_filter && workspace_root_filter[0] &&
            strcmp(meta.workspace_root, workspace_root_filter) != 0) {
            continue;
        }
        if (all_cnt >= all_cap) {
            size_t ncap = all_cap * 2;
            session_list_entry_t* na = (session_list_entry_t*)realloc(
                all, ncap * sizeof(session_list_entry_t));
            if (!na) {
                break;
            }
            all = na;
            all_cap = ncap;
        }
        all[all_cnt].meta = meta;
        all[all_cnt].mtime_ns = mtime_ns;
        all_cnt++;
    }
    closedir(d);

    qsort(all, all_cnt, sizeof(session_list_entry_t), cmp_session_entry_desc);
    size_t take = (all_cnt < max_items) ? all_cnt : max_items;
    for (size_t i = 0; i < take; i++) {
        out_items[i] = all[i].meta;
    }
    free(all);
    return (int)take;
}

int
pico_cli_session_find_latest(const char* workspace_root, char* out_id, size_t cap)
{
    if (!out_id || cap == 0) {
        return -1;
    }
    out_id[0] = '\0';
    pico_cli_session_meta_t latest;
    int n = pico_cli_session_list(workspace_root, &latest, 1);
    if (n <= 0) {
        return -1;
    }
    return snprintf(out_id, cap, "%s", latest.id) < (int)cap ? 0 : -1;
}

/* -------------------------------------------------------------------------- */
/* Undo snapshot stack                                                        */
/* -------------------------------------------------------------------------- */

static void
undo_turn_free(pico_undo_turn_t* t)
{
    if (!t) {
        return;
    }
    for (size_t i = 0; i < t->count; i++) {
        free(t->files[i].abs_path);
        free(t->files[i].rel_path);
        free(t->files[i].content);
    }
    free(t->files);
    memset(t, 0, sizeof(*t));
}

void
pico_undo_stack_init(pico_undo_stack_t* st)
{
    if (st) {
        memset(st, 0, sizeof(*st));
    }
}

void
pico_undo_stack_free(pico_undo_stack_t* st)
{
    if (!st) {
        return;
    }
    pico_undo_stack_clear(st);
}

void
pico_undo_stack_clear(pico_undo_stack_t* st)
{
    if (!st) {
        return;
    }
    for (size_t i = 0; i < st->turn_count; i++) {
        undo_turn_free(&st->turns[i]);
    }
    undo_turn_free(&st->pending);
    st->turn_count = 0;
    st->in_turn = false;
}

void
pico_undo_begin_turn(pico_undo_stack_t* st, size_t history_len_before)
{
    pico_undo_begin_turn_labeled(st, history_len_before, "");
}

void
pico_undo_begin_turn_labeled(pico_undo_stack_t* st,
                             size_t             history_len_before,
                             const char*        label)
{
    if (!st) {
        return;
    }
    undo_turn_free(&st->pending);
    st->pending.history_len_before = history_len_before;
    st->pending.label[0] = '\0';
    if (label && label[0]) {
        size_t pos = 0;
        for (const char* p = label; *p && pos + 1 < sizeof(st->pending.label); p++) {
            if (*p == '\n' || *p == '\r' || *p == '\t') {
                if (pos > 0 && st->pending.label[pos - 1] != ' ') {
                    st->pending.label[pos++] = ' ';
                }
            } else {
                st->pending.label[pos++] = *p;
            }
        }
        st->pending.label[pos] = '\0';
    }
    st->in_turn = true;
}

static void
snapshot_codex_patch_paths(pico_undo_stack_t* st, const char* workspace_root, const char* patch)
{
    if (!st || !workspace_root || !patch || !strstr(patch, "*** Begin Patch")) {
        return;
    }
    const char* p = patch;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && p[len - 1] == '\r') {
            len--;
        }
        const char* path_start = NULL;
        size_t      plen = 0;
        if (len > 14 && strncmp(p, "*** Add File: ", 14) == 0) {
            path_start = p + 14;
            plen = len - 14;
        } else if (len > 17 && strncmp(p, "*** Update File: ", 17) == 0) {
            path_start = p + 17;
            plen = len - 17;
        } else if (len > 17 && strncmp(p, "*** Delete File: ", 17) == 0) {
            path_start = p + 17;
            plen = len - 17;
        } else if (len > 13 && strncmp(p, "*** Move to: ", 13) == 0) {
            path_start = p + 13;
            plen = len - 13;
        }
        if (path_start && plen > 0 && plen < PATH_MAX) {
            char rel[PATH_MAX];
            memcpy(rel, path_start, plen);
            rel[plen] = '\0';
            while (plen > 0 && (rel[plen - 1] == ' ' || rel[plen - 1] == '\t')) {
                rel[--plen] = '\0';
            }
            if (rel[0]) {
                pico_undo_snapshot_file(st, workspace_root, rel);
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
}

void
pico_undo_snapshot_apply_patch_args(pico_undo_stack_t* st,
                                    const char*        workspace_root,
                                    const char*        args_json)
{
    if (!st || !st->in_turn || !workspace_root || !args_json || !args_json[0]) {
        return;
    }
    csilk_json_t* a = csilk_json_parse(args_json);
    if (!a || !csilk_json_is_object(a)) {
        csilk_json_free(a);
        return;
    }
    const char* path = csilk_json_get_string(a, "path");
    if (path && path[0]) {
        pico_undo_snapshot_file(st, workspace_root, path);
    }
    const char* patch = csilk_json_get_string(a, "patch");
    if (patch && patch[0]) {
        snapshot_codex_patch_paths(st, workspace_root, patch);
    }
    csilk_json_free(a);
}

static int
git_exec_capture(const char*        ws,
                 const char*        tmp_index,
                 char* const        argv[],
                 char*              out_buf,
                 size_t             out_cap)
{
    if (out_buf && out_cap > 0) {
        out_buf[0] = '\0';
    }
    int pfd[2] = {-1, -1};
    if (out_buf && out_cap > 0 && pipe(pfd) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            close(pfd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            dup2(pfd[1], STDOUT_FILENO);
            close(pfd[1]);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                if (dn > STDERR_FILENO) {
                    close(dn);
                }
            }
        }
        int dn_err = open("/dev/null", O_WRONLY);
        if (dn_err >= 0) {
            dup2(dn_err, STDERR_FILENO);
            if (dn_err > STDERR_FILENO) {
                close(dn_err);
            }
        }
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        if (tmp_index && tmp_index[0]) {
            setenv("GIT_INDEX_FILE", tmp_index, 1);
        }
        if (ws && ws[0] && chdir(ws) != 0) {
            _exit(126);
        }
        execvp("git", argv);
        _exit(127);
    }
    if (pfd[1] >= 0) {
        close(pfd[1]);
    }
    size_t pos = 0;
    if (pfd[0] >= 0 && out_buf && out_cap > 1) {
        while (pos + 1 < out_cap) {
            ssize_t n = read(pfd[0], out_buf + pos, out_cap - 1 - pos);
            if (n > 0) {
                pos += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        out_buf[pos] = '\0';
        close(pfd[0]);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static bool
git_is_valid_sha40(const char* s)
{
    if (!s || strlen(s) != 40) {
        return false;
    }
    for (int i = 0; i < 40; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool
git_capture_ghost_tree(const char* workspace_root, char* out_sha, size_t sha_cap)
{
    if (out_sha && sha_cap > 0) {
        out_sha[0] = '\0';
    }
    if (!workspace_root || !workspace_root[0] || !out_sha || sha_cap < 41) {
        return false;
    }
    char check[64] = {0};
    char* const chk_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"--is-inside-work-tree", NULL};
    if (git_exec_capture(workspace_root, NULL, chk_argv, check, sizeof(check)) != 0 ||
        strncmp(check, "true", 4) != 0) {
        return false;
    }

    char tmp_idx[] = "/tmp/pico-ghost-idx-XXXXXX";
    int  tfd = mkstemp(tmp_idx);
    if (tfd < 0) {
        return false;
    }
    close(tfd);
    /* Remove empty placeholder so git creates a fresh binary index */
    unlink(tmp_idx);

    char* const rt_argv[] = {(char*)"git", (char*)"read-tree", (char*)"HEAD", NULL};
    (void)git_exec_capture(workspace_root, tmp_idx, rt_argv, NULL, 0);

    char* const add_argv[] = {(char*)"git", (char*)"add", (char*)"-A", (char*)"--", (char*)".", NULL};
    if (git_exec_capture(workspace_root, tmp_idx, add_argv, NULL, 0) != 0) {
        unlink(tmp_idx);
        return false;
    }

    char sha_buf[128] = {0};
    char* const wt_argv[] = {(char*)"git", (char*)"write-tree", NULL};
    int wrc = git_exec_capture(workspace_root, tmp_idx, wt_argv, sha_buf, sizeof(sha_buf));
    unlink(tmp_idx);
    if (wrc != 0) {
        return false;
    }
    size_t sl = strlen(sha_buf);
    while (sl > 0 && (sha_buf[sl - 1] == '\n' || sha_buf[sl - 1] == '\r' || sha_buf[sl - 1] == ' ')) {
        sha_buf[--sl] = '\0';
    }
    if (!git_is_valid_sha40(sha_buf)) {
        return false;
    }
    snprintf(out_sha, sha_cap, "%s", sha_buf);
    return true;
}

static int
git_restore_ghost_tree(const char* workspace_root,
                       const char* ghost_tree,
                       char*       summary_buf,
                       size_t      summary_cap)
{
    if (!workspace_root || !workspace_root[0] || !git_is_valid_sha40(ghost_tree)) {
        return 0;
    }
    char cur_tree[64] = {0};
    bool have_cur = git_capture_ghost_tree(workspace_root, cur_tree, sizeof(cur_tree));
    if (have_cur && strcmp(cur_tree, ghost_tree) == 0) {
        return 0;
    }

    /* 1. Compute files added after ghost_tree so we can delete them */
    char* added_list = NULL;
    if (have_cur) {
        added_list = (char*)calloc(65536, 1);
        if (added_list) {
            char* const diff_argv[] = {
                (char*)"git",
                (char*)"diff-tree",
                (char*)"-r",
                (char*)"--name-only",
                (char*)"--diff-filter=A",
                (char*)ghost_tree,
                (char*)cur_tree,
                NULL,
            };
            (void)git_exec_capture(workspace_root, NULL, diff_argv, added_list, 65536);
        }
    }

    /* 2. Compute files modified/deleted relative to ghost_tree for summary */
    char* changed_list = (char*)calloc(32768, 1);
    if (have_cur && changed_list) {
        char* const ch_argv[] = {
            (char*)"git",
            (char*)"diff-tree",
            (char*)"-r",
            (char*)"--name-only",
            (char*)ghost_tree,
            (char*)cur_tree,
            NULL,
        };
        (void)git_exec_capture(workspace_root, NULL, ch_argv, changed_list, 32768);
    }

    /* 3. Restore all files from ghost_tree using an isolated temp GIT_INDEX_FILE */
    char tmp_idx[] = "/tmp/pico-ghost-rst-XXXXXX";
    int  tfd = mkstemp(tmp_idx);
    if (tfd < 0) {
        free(added_list);
        free(changed_list);
        return -1;
    }
    close(tfd);
    unlink(tmp_idx);

    char* const rt_argv[] = {(char*)"git", (char*)"read-tree", (char*)ghost_tree, NULL};
    int rrc = git_exec_capture(workspace_root, tmp_idx, rt_argv, NULL, 0);
    if (rrc == 0) {
        char* const co_argv[] = {
            (char*)"git", (char*)"checkout-index", (char*)"-a", (char*)"-f", NULL};
        rrc = git_exec_capture(workspace_root, tmp_idx, co_argv, NULL, 0);
    }
    unlink(tmp_idx);

    int restored = 0;
    if (rrc == 0 && added_list && added_list[0]) {
        char* save = NULL;
        for (char* ln = strtok_r(added_list, "\r\n", &save); ln; ln = strtok_r(NULL, "\r\n", &save)) {
            if (!ln[0] || strstr(ln, "..") != NULL || ln[0] == '/') {
                continue;
            }
            char full[PATH_MAX];
            if (snprintf(full, sizeof(full), "%s/%s", workspace_root, ln) < (int)sizeof(full)) {
                if (unlink(full) == 0 || errno == ENOENT) {
                    restored++;
                }
            }
        }
    }

    cs_buf_t sb = {0};
    if (rrc == 0 && changed_list && changed_list[0]) {
        char* save = NULL;
        for (char* ln = strtok_r(changed_list, "\r\n", &save); ln; ln = strtok_r(NULL, "\r\n", &save)) {
            if (!ln[0]) {
                continue;
            }
            if (sb.len > 0) {
                cs_buf_append(&sb, ", ");
            }
            cs_buf_append(&sb, ln);
            restored++;
        }
    } else if (rrc == 0 && restored == 0) {
        restored = 1;
        cs_buf_append(&sb, "workspace snapshot");
    }

    free(added_list);
    free(changed_list);
    if (summary_buf && summary_cap > 0) {
        snprintf(summary_buf, summary_cap, "%s", sb.data ? sb.data : "");
    }
    free(sb.data);
    return (rrc == 0) ? restored : -1;
}

void
pico_undo_begin_turn_git(pico_undo_stack_t* st,
                         size_t             history_len_before,
                         const char*        label,
                         const char*        workspace_root)
{
    pico_undo_begin_turn_labeled(st, history_len_before, label);
    if (!st || !workspace_root || !workspace_root[0]) {
        return;
    }
    char sha[64] = {0};
    if (git_capture_ghost_tree(workspace_root, sha, sizeof(sha))) {
        st->pending.is_git_snapshot = true;
        snprintf(st->pending.ghost_tree, sizeof(st->pending.ghost_tree), "%s", sha);
        snprintf(st->pending.workspace_root, sizeof(st->pending.workspace_root), "%s", workspace_root);
    }
}

void
pico_undo_mark_mutation(pico_undo_stack_t* st)
{
    if (st && st->in_turn) {
        st->pending.had_mutation = true;
    }
}

void
pico_undo_snapshot_file_ex(pico_undo_stack_t* st,
                           const char*        workspace_root,
                           const char* const* extra_writable_dirs,
                           size_t             extra_writable_dir_count,
                           const char*        rel_path)
{
    if (!st || !st->in_turn || !workspace_root || !rel_path || !rel_path[0]) {
        return;
    }
    char resolved[PATH_MAX];
    char err[256] = {0};
    if (coding_resolve_path_ex(workspace_root,
                               extra_writable_dirs,
                               extra_writable_dir_count,
                               rel_path,
                               true,
                               false,
                               false,
                               resolved,
                               sizeof(resolved),
                               err,
                               sizeof(err)) != 0) {
        return;
    }

    for (size_t i = 0; i < st->pending.count; i++) {
        if (st->pending.files[i].abs_path &&
            strcmp(st->pending.files[i].abs_path, resolved) == 0) {
            return; /* Already snapshotted before first edit this turn */
        }
    }

    pico_undo_file_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.abs_path = strdup(resolved);
    rec.rel_path = strdup(rel_path);
    if (!rec.abs_path || !rec.rel_path) {
        free(rec.abs_path);
        free(rec.rel_path);
        return;
    }

    struct stat sb;
    if (stat(resolved, &sb) == 0 && S_ISREG(sb.st_mode)) {
        if ((size_t)sb.st_size > PICO_UNDO_FILE_MAX_BYTES) {
            free(rec.abs_path);
            free(rec.rel_path);
            return;
        }
        bool   trunc = false;
        size_t flen = 0;
        char*  bytes = read_file_limited(resolved, PICO_UNDO_FILE_MAX_BYTES, &flen, &trunc);
        if (!bytes || trunc) {
            free(bytes);
            free(rec.abs_path);
            free(rec.rel_path);
            return;
        }
        rec.existed = true;
        rec.content = bytes;
        rec.content_len = flen;
        rec.mode = sb.st_mode & 0777;
    } else {
        rec.existed = false;
        rec.mode = 0644;
    }

    if (st->pending.count >= st->pending.cap) {
        size_t ncap = (st->pending.cap == 0) ? 8 : st->pending.cap * 2;
        pico_undo_file_t* nf = (pico_undo_file_t*)realloc(
            st->pending.files, ncap * sizeof(pico_undo_file_t));
        if (!nf) {
            free(rec.abs_path);
            free(rec.rel_path);
            free(rec.content);
            return;
        }
        st->pending.files = nf;
        st->pending.cap = ncap;
    }
    st->pending.files[st->pending.count++] = rec;
}

void
pico_undo_snapshot_file(pico_undo_stack_t* st,
                        const char*        workspace_root,
                        const char*        rel_path)
{
    pico_undo_snapshot_file_ex(st, workspace_root, NULL, 0, rel_path);
}

void
pico_undo_commit_turn(pico_undo_stack_t* st)
{
    if (!st || !st->in_turn) {
        return;
    }
    st->in_turn = false;
    bool changed = (st->pending.count > 0);
    if (st->pending.is_git_snapshot && st->pending.ghost_tree[0]) {
        char after_sha[64] = {0};
        if (git_capture_ghost_tree(st->pending.workspace_root, after_sha, sizeof(after_sha))) {
            changed = (strcmp(after_sha, st->pending.ghost_tree) != 0);
        } else if (st->pending.had_mutation) {
            changed = true;
        }
    }
    if (!changed) {
        undo_turn_free(&st->pending);
        return;
    }
    if (st->turn_count >= PICO_UNDO_MAX_TURNS) {
        undo_turn_free(&st->turns[0]);
        memmove(&st->turns[0],
                &st->turns[1],
                (PICO_UNDO_MAX_TURNS - 1) * sizeof(pico_undo_turn_t));
        st->turn_count = PICO_UNDO_MAX_TURNS - 1;
    }
    st->turns[st->turn_count++] = st->pending;
    memset(&st->pending, 0, sizeof(st->pending));
}

void
pico_undo_discard_turn(pico_undo_stack_t* st)
{
    if (!st) {
        return;
    }
    undo_turn_free(&st->pending);
    st->in_turn = false;
}

int
pico_undo_pop_and_restore(pico_undo_stack_t* st,
                          char*              summary_buf,
                          size_t             summary_cap,
                          size_t*            out_history_len_before)
{
    if (summary_buf && summary_cap > 0) {
        summary_buf[0] = '\0';
    }
    if (!st || st->turn_count == 0) {
        return 0;
    }
    pico_undo_turn_t turn = st->turns[--st->turn_count];
    memset(&st->turns[st->turn_count], 0, sizeof(pico_undo_turn_t));

    if (out_history_len_before) {
        *out_history_len_before = turn.history_len_before;
    }

    int      restored = 0;
    bool     ghost_restored = false;
    cs_buf_t sb = {0};
    if (turn.is_git_snapshot && turn.ghost_tree[0] && turn.workspace_root[0]) {
        char gsum[1024] = {0};
        int  gr = git_restore_ghost_tree(turn.workspace_root, turn.ghost_tree, gsum, sizeof(gsum));
        if (gr >= 0) {
            restored = gr;
            ghost_restored = (gr > 0);
            if (gsum[0]) {
                cs_buf_append(&sb, gsum);
            }
        }
    }
    for (size_t i = 0; !ghost_restored && i < turn.count; i++) {
        const pico_undo_file_t* f = &turn.files[i];
        bool ok = false;
        if (f->existed) {
            char dir_copy[PATH_MAX];
            snprintf(dir_copy, sizeof(dir_copy), "%s", f->abs_path);
            char* slash = strrchr(dir_copy, '/');
            if (slash && slash != dir_copy) {
                *slash = '\0';
                (void)ensure_dir_recursive(dir_copy, 0755);
            }
            ok = (write_file_atomic_mode(
                      f->abs_path, f->content ? f->content : "", f->content_len, f->mode) == 0);
        } else {
            if (unlink(f->abs_path) == 0 || errno == ENOENT) {
                ok = true;
            }
        }
        if (ok) {
            if (restored > 0) {
                cs_buf_append(&sb, ", ");
            }
            cs_buf_append(&sb, f->rel_path ? f->rel_path : f->abs_path);
            if (!f->existed) {
                cs_buf_append(&sb, " (deleted)");
            }
            restored++;
        }
    }
    undo_turn_free(&turn);

    if (summary_buf && summary_cap > 0) {
        snprintf(summary_buf, summary_cap, "%s", sb.data ? sb.data : "");
    }
    free(sb.data);
    return restored;
}

int
pico_undo_rewind_to(pico_undo_stack_t* st,
                    size_t             target_count,
                    char*              summary_buf,
                    size_t             summary_cap,
                    size_t*            out_history_len_before)
{
    if (summary_buf && summary_cap > 0) {
        summary_buf[0] = '\0';
    }
    if (!st || target_count >= st->turn_count) {
        return 0;
    }
    int      total_restored = 0;
    cs_buf_t sb = {0};
    while (st->turn_count > target_count) {
        char   step_sum[512] = {0};
        size_t hlen = 0;
        int    n = pico_undo_pop_and_restore(st, step_sum, sizeof(step_sum), &hlen);
        if (n > 0) {
            total_restored += n;
            if (step_sum[0]) {
                if (sb.len > 0) {
                    cs_buf_append(&sb, ", ");
                }
                cs_buf_append(&sb, step_sum);
            }
        }
        if (out_history_len_before) {
            *out_history_len_before = hlen;
        }
    }
    if (summary_buf && summary_cap > 0) {
        snprintf(summary_buf, summary_cap, "%s", sb.data ? sb.data : "");
    }
    free(sb.data);
    return total_restored;
}

void
pico_undo_format_touched_files(const pico_undo_stack_t* st, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!st || st->turn_count == 0) {
        return;
    }
    size_t pos = 0;
    for (size_t t = 0; t < st->turn_count; t++) {
        const pico_undo_turn_t* turn = &st->turns[t];
        for (size_t f = 0; f < turn->count; f++) {
            const char* rp = turn->files[f].rel_path;
            if (!rp || !rp[0]) {
                continue;
            }
            /* Skip duplicates */
            bool dup = false;
            const char* p = out;
            size_t rlen = strlen(rp);
            while (*p) {
                while (*p == ',' || *p == ' ') {
                    p++;
                }
                const char* sep = strchr(p, ',');
                size_t      tok_len = sep ? (size_t)(sep - p) : strlen(p);
                if (tok_len == rlen && strncmp(p, rp, rlen) == 0) {
                    dup = true;
                    break;
                }
                p = sep ? sep + 1 : p + tok_len;
            }
            if (dup) {
                continue;
            }
            size_t need = (pos > 0 ? 2 : 0) + rlen;
            if (pos + need + 1 >= cap) {
                return;
            }
            if (pos > 0) {
                out[pos++] = ',';
                out[pos++] = ' ';
            }
            memcpy(out + pos, rp, rlen);
            pos += rlen;
            out[pos] = '\0';
        }
    }
}

csilk_json_t*
pico_undo_checkpoints_to_json(const pico_undo_stack_t* st)
{
    csilk_json_t* arr = csilk_json_array();
    if (!st || !arr) {
        return arr;
    }
    for (size_t i = 0; i < st->turn_count; i++) {
        const pico_undo_turn_t* t = &st->turns[i];
        if (!t->is_git_snapshot || !t->ghost_tree[0]) {
            continue;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "ghost_tree", t->ghost_tree);
        csilk_json_add_string(o, "workspace_root", t->workspace_root);
        csilk_json_add_string(o, "label", t->label);
        csilk_json_add_number(o, "history_len_before", (double)t->history_len_before);
        csilk_json_array_append(arr, o);
    }
    return arr;
}

int
pico_undo_checkpoints_from_json(pico_undo_stack_t* st, const csilk_json_t* arr)
{
    if (!st || !arr || !csilk_json_is_array(arr)) {
        return 0;
    }
    int    loaded = 0;
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n && st->turn_count < PICO_UNDO_MAX_TURNS; i++) {
        const csilk_json_t* o = csilk_json_array_get(arr, i);
        if (!o || !csilk_json_is_object(o)) {
            continue;
        }
        const char* sha = csilk_json_get_string(o, "ghost_tree");
        const char* ws = csilk_json_get_string(o, "workspace_root");
        const char* lbl = csilk_json_get_string(o, "label");
        if (!sha || !git_is_valid_sha40(sha) || !ws || !ws[0]) {
            continue;
        }
        pico_undo_turn_t* t = &st->turns[st->turn_count++];
        memset(t, 0, sizeof(*t));
        t->is_git_snapshot = true;
        snprintf(t->ghost_tree, sizeof(t->ghost_tree), "%s", sha);
        snprintf(t->workspace_root, sizeof(t->workspace_root), "%s", ws);
        if (lbl) {
            snprintf(t->label, sizeof(t->label), "%s", lbl);
        }
        int64_t hl = csilk_json_as_int64(csilk_json_get(o, "history_len_before"), 0);
        t->history_len_before = (hl > 0) ? (size_t)hl : 0;
        loaded++;
    }
    return loaded;
}

/* -------------------------------------------------------------------------- */
/* @file mentions & workspace file discovery                                  */
/* -------------------------------------------------------------------------- */

static bool
is_mention_char(unsigned char c)
{
    return c > 0x20 && c != '@' && c != '"' && c != '\'' && c != '<' && c != '>' && c != '|';
}

/* Parse optional :L10-L30 / :10-30 / :L25 / :25 suffix and truncate cand in-place. */
static bool
parse_line_range_suffix(char* cand, size_t* out_start, size_t* out_end)
{
    if (out_start) {
        *out_start = 0;
    }
    if (out_end) {
        *out_end = 0;
    }
    if (!cand || !cand[0]) {
        return false;
    }
    char* colon = strrchr(cand, ':');
    if (!colon || colon == cand || !colon[1]) {
        return false;
    }
    const char* p = colon + 1;
    if (*p == 'L' || *p == 'l') {
        p++;
    }
    if (!isdigit((unsigned char)*p)) {
        return false;
    }
    char*  endp = NULL;
    unsigned long start = strtoul(p, &endp, 10);
    if (start == 0 || !endp) {
        return false;
    }
    unsigned long end = start;
    if (*endp == '-') {
        p = endp + 1;
        if (*p == 'L' || *p == 'l') {
            p++;
        }
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
        end = strtoul(p, &endp, 10);
        if (end < start || !endp) {
            return false;
        }
    }
    if (*endp != '\0') {
        return false;
    }
    *colon = '\0';
    if (out_start) {
        *out_start = (size_t)start;
    }
    if (out_end) {
        *out_end = (size_t)end;
    }
    return true;
}

static char*
extract_line_range(const char* src,
                   size_t      src_len,
                   size_t      line_start,
                   size_t      line_end,
                   size_t      max_bytes,
                   size_t*     out_len,
                   bool*       out_truncated)
{
    if (out_len) {
        *out_len = 0;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    cs_buf_t sb = {0};
    size_t   lineno = 1;
    size_t   i = 0;
    while (i < src_len && lineno <= line_end) {
        size_t lstart = i;
        while (i < src_len && src[i] != '\n') {
            i++;
        }
        size_t lend = i;
        if (i < src_len && src[i] == '\n') {
            i++;
        }
        if (lineno >= line_start) {
            char prefix[32];
            int  plen = snprintf(prefix, sizeof(prefix), "%4zu: ", lineno);
            size_t body_len = lend - lstart;
            if (body_len > 0 && src[lend - 1] == '\r') {
                body_len--;
            }
            if (sb.len + (size_t)plen + body_len + 1 > max_bytes) {
                if (out_truncated) {
                    *out_truncated = true;
                }
                break;
            }
            cs_buf_append_n(&sb, prefix, (size_t)plen);
            if (body_len > 0) {
                cs_buf_append_n(&sb, src + lstart, body_len);
            }
            cs_buf_append_n(&sb, "\n", 1);
        }
        lineno++;
    }
    if (out_len) {
        *out_len = sb.len;
    }
    return sb.data ? sb.data : strdup("");
}

char*
pico_cli_expand_at_mentions(const char* workspace_root,
                            const char* prompt,
                            char*       out_attached_summary,
                            size_t      summary_cap)
{
    if (out_attached_summary && summary_cap > 0) {
        out_attached_summary[0] = '\0';
    }
    if (!prompt) {
        return strdup("");
    }
    if (!workspace_root || !workspace_root[0] || !strchr(prompt, '@')) {
        return strdup(prompt);
    }

    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        return strdup(prompt);
    }

    cs_buf_t attached = {0};
    cs_buf_t summary = {0};
    char*    seen_keys[16];
    size_t   seen_cnt = 0;
    size_t   total_attached = 0;

    const char* p = prompt;
    while (*p) {
        bool at_boundary = (p == prompt || isspace((unsigned char)p[-1]) ||
                            p[-1] == '(' || p[-1] == '[' || p[-1] == ',');
        if (*p == '@' && at_boundary && is_mention_char((unsigned char)p[1])) {
            const char* start = p + 1;
            const char* end = start;
            while (*end && is_mention_char((unsigned char)*end)) {
                end++;
            }
            size_t tlen = (size_t)(end - start);
            if (tlen > 0 && tlen < 512) {
                char cand[512];
                memcpy(cand, start, tlen);
                cand[tlen] = '\0';

                /* Strip sentence-ending punctuation before checking :L10-L30 suffix */
                size_t trim_len = tlen;
                while (trim_len > 0) {
                    char last = cand[trim_len - 1];
                    if (last == ',' || last == '.' || last == ';' || last == ')' || last == ']') {
                        cand[--trim_len] = '\0';
                    } else {
                        break;
                    }
                }

                char   resolved[PATH_MAX];
                char   err[128];
                bool   found = false;
                bool   has_range = false;
                size_t line_start = 0;
                size_t line_end = 0;

                /* Try parsing optional :L10-L30 / :10-30 / :25 suffix first */
                char   cand_no_range[512];
                snprintf(cand_no_range, sizeof(cand_no_range), "%s", cand);
                size_t rs = 0, re = 0;
                if (parse_line_range_suffix(cand_no_range, &rs, &re)) {
                    if (coding_resolve_path(root_real,
                                            cand_no_range,
                                            false,
                                            false,
                                            false,
                                            resolved,
                                            sizeof(resolved),
                                            err,
                                            sizeof(err)) == 0) {
                        struct stat st;
                        if (stat(resolved, &st) == 0 && S_ISREG(st.st_mode)) {
                            found = true;
                            has_range = true;
                            line_start = rs;
                            line_end = re;
                        }
                    }
                }

                /* Fall back to full token / trailing punctuation stripping */
                if (!found) {
                    size_t clen = tlen;
                    while (clen > 0) {
                        cand[clen] = '\0';
                        if (coding_resolve_path(root_real,
                                                cand,
                                                false,
                                                false,
                                                false,
                                                resolved,
                                                sizeof(resolved),
                                                err,
                                                sizeof(err)) == 0) {
                            struct stat st;
                            if (stat(resolved, &st) == 0 && S_ISREG(st.st_mode)) {
                                found = true;
                                break;
                            }
                        }
                        char last = cand[clen - 1];
                        if (last == ',' || last == '.' || last == ';' || last == ':' ||
                            last == ')' || last == ']') {
                            clen--;
                            continue;
                        }
                        break;
                    }
                }

                if (found && seen_cnt < 16 && total_attached < PICO_AT_TOTAL_MAX_BYTES) {
                    char dedup_key[PATH_MAX + 64];
                    if (has_range) {
                        snprintf(dedup_key,
                                 sizeof(dedup_key),
                                 "%s:%zu-%zu",
                                 resolved,
                                 line_start,
                                 line_end);
                    } else {
                        snprintf(dedup_key, sizeof(dedup_key), "%s", resolved);
                    }
                    bool dup = false;
                    for (size_t k = 0; k < seen_cnt; k++) {
                        if (strcmp(seen_keys[k], dedup_key) == 0) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        size_t remaining = PICO_AT_TOTAL_MAX_BYTES - total_attached;
                        size_t limit = remaining < PICO_AT_FILE_MAX_BYTES
                                           ? remaining
                                           : PICO_AT_FILE_MAX_BYTES;
                        size_t flen = 0;
                        bool   trunc = false;
                        char*  bytes = NULL;
                        bool   is_bin = false;
                        if (has_range) {
                            size_t full_len = 0;
                            bool   full_trunc = false;
                            char*  full_bytes = read_file_limited(resolved, 2 * 1024 * 1024, &full_len, &full_trunc);
                            if (full_bytes) {
                                size_t probe = full_len < 4096 ? full_len : 4096;
                                is_bin = (probe > 0 && memchr(full_bytes, '\0', probe) != NULL);
                                if (!is_bin) {
                                    bytes = extract_line_range(full_bytes,
                                                               full_len,
                                                               line_start,
                                                               line_end,
                                                               limit,
                                                               &flen,
                                                               &trunc);
                                }
                                free(full_bytes);
                            }
                        } else {
                            bytes = read_file_limited(resolved, limit, &flen, &trunc);
                            if (bytes) {
                                size_t probe = flen < 4096 ? flen : 4096;
                                is_bin = (probe > 0 && memchr(bytes, '\0', probe) != NULL);
                            }
                        }
                        if (bytes && !is_bin) {
                            seen_keys[seen_cnt++] = strdup(dedup_key);
                            const char* disp = rel_from_root(root_real, resolved);
                            char        label[PATH_MAX + 64];
                            if (has_range) {
                                if (line_start == line_end) {
                                    snprintf(label, sizeof(label), "%s:L%zu", disp, line_start);
                                } else {
                                    snprintf(label, sizeof(label), "%s:L%zu-L%zu", disp, line_start, line_end);
                                }
                            } else {
                                snprintf(label, sizeof(label), "%s", disp);
                            }
                            if (attached.len == 0) {
                                cs_buf_append(&attached, "\n\n[REFERENCED FILES]\n");
                            }
                            cs_buf_append(&attached, "--- ");
                            cs_buf_append(&attached, label);
                            cs_buf_append(&attached, " ---\n");
                            cs_buf_append_n(&attached, bytes, flen);
                            if (flen == 0 || bytes[flen - 1] != '\n') {
                                cs_buf_append(&attached, "\n");
                            }
                            if (trunc) {
                                cs_buf_append(&attached, "... (truncated)\n");
                            }
                            total_attached += flen;
                            if (summary.len > 0) {
                                cs_buf_append(&summary, ", ");
                            }
                            cs_buf_append(&summary, label);
                        }
                        free(bytes);
                    }
                }
            }
            p = end;
            continue;
        }
        p++;
    }

    for (size_t k = 0; k < seen_cnt; k++) {
        free(seen_keys[k]);
    }
    if (out_attached_summary && summary_cap > 0 && summary.data) {
        snprintf(out_attached_summary, summary_cap, "%s", summary.data);
    }
    free(summary.data);

    if (!attached.data || attached.len == 0) {
        free(attached.data);
        return strdup(prompt);
    }

    cs_buf_t out = {0};
    cs_buf_append(&out, prompt);
    cs_buf_append_n(&out, attached.data, attached.len);
    free(attached.data);
    return out.data ? out.data : strdup(prompt);
}

typedef struct {
    char* path;
    int   score;
} file_cand_t;

static int
cmp_file_cand(const void* a, const void* b)
{
    const file_cand_t* ca = (const file_cand_t*)a;
    const file_cand_t* cb = (const file_cand_t*)b;
    if (ca->score != cb->score) {
        return ca->score - cb->score;
    }
    size_t la = strlen(ca->path);
    size_t lb = strlen(cb->path);
    if (la != lb) {
        return (la < lb) ? -1 : 1;
    }
    return strcmp(ca->path, cb->path);
}

/* Case-insensitive fuzzy subsequence score; returns -1 if query is not a subsequence. */
static int
fuzzy_subseq_score(const char* rel, const char* query)
{
    size_t qi = 0;
    int    score = 30;
    int    prev_idx = -1;
    for (int ri = 0; rel[ri] && query[qi]; ri++) {
        if (tolower((unsigned char)rel[ri]) == tolower((unsigned char)query[qi])) {
            if (prev_idx >= 0) {
                int gap = ri - prev_idx - 1;
                score += (gap < 8 ? gap : 8);
            } else {
                score += (ri < 12 ? ri : 12);
            }
            if (ri == 0 || rel[ri - 1] == '/' || rel[ri - 1] == '_' || rel[ri - 1] == '-' ||
                rel[ri - 1] == '.') {
                score -= 2;
            }
            prev_idx = ri;
            qi++;
        }
    }
    return query[qi] == '\0' ? (score < 21 ? 21 : score) : -1;
}

static int
score_file_match(const char* rel, const char* base, const char* query)
{
    if (!query || !query[0]) {
        return 0;
    }
    size_t qlen = strlen(query);
    if (strncasecmp(rel, query, qlen) == 0) {
        return 0;
    }
    if (strncasecmp(base, query, qlen) == 0) {
        return 10;
    }
    if (strcasestr_local(rel, query) != NULL) {
        return 20;
    }
    return fuzzy_subseq_score(rel, query);
}

static bool
push_file_cand(file_cand_t** cands, size_t* count, size_t* cap, const char* rel, int score)
{
    if (*count >= *cap) {
        size_t ncap = (*cap == 0) ? 64 : (*cap * 2);
        file_cand_t* nc = (file_cand_t*)realloc(*cands, ncap * sizeof(file_cand_t));
        if (!nc) {
            return false;
        }
        *cands = nc;
        *cap = ncap;
    }
    (*cands)[*count].path = strdup(rel);
    if (!(*cands)[*count].path) {
        return false;
    }
    (*cands)[*count].score = score;
    (*count)++;
    return true;
}

static bool
scan_files_rg(const char*   root_real,
              const char*   query,
              file_cand_t** cands,
              size_t*       count,
              size_t*       cap,
              size_t        hard_limit)
{
    int pfd[2];
    if (pipe(pfd) != 0) {
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        close(pfd[0]);
        if (chdir(root_real) != 0) {
            _exit(127);
        }
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char* const argv[] = {
            (char*)"rg",
            (char*)"--files",
            (char*)"--no-ignore-global",
            (char*)"--color=never",
            NULL
        };
        execvp("rg", argv);
        _exit(127);
    }
    close(pfd[1]);
    FILE* fp = fdopen(pfd[0], "r");
    if (!fp) {
        close(pfd[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        return false;
    }
    char*   line = NULL;
    size_t  lcap = 0;
    ssize_t n;
    while (*count < hard_limit && (n = getline(&line, &lcap, fp)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        const char* rel = line;
        if (rel[0] == '.' && rel[1] == '/') {
            rel += 2;
        }
        const char* base = strrchr(rel, '/');
        base = base ? (base + 1) : rel;
        int score = score_file_match(rel, base, query);
        if (score < 0) {
            continue;
        }
        if (!push_file_cand(cands, count, cap, rel, score)) {
            break;
        }
    }
    free(line);
    fclose(fp);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) {
        return false;
    }
    if (!WIFEXITED(st)) {
        return false;
    }
    int code = WEXITSTATUS(st);
    /* rg returns 0 on matches, 1 on no files found, 127 if rg missing */
    return code == 0 || code == 1;
}

static void
scan_files_walk(const char*   root_real,
                const char*   dir_path,
                int           depth,
                const char*   query,
                file_cand_t** cands,
                size_t*       count,
                size_t*       cap,
                size_t        hard_limit)
{
    if (depth > 6 || *count >= hard_limit) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL && *count < hard_limit) {
        if (should_skip_scan_dir(ent->d_name)) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            scan_files_walk(root_real, full, depth + 1, query, cands, count, cap, hard_limit);
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            continue;
        }
        const char* rel = rel_from_root(root_real, full);
        int         score = score_file_match(rel, ent->d_name, query);
        if (score < 0) {
            continue;
        }
        if (!push_file_cand(cands, count, cap, rel, score)) {
            break;
        }
    }
    closedir(d);
}

size_t
pico_cli_find_workspace_files(const char* workspace_root,
                              const char* query,
                              char**      out_paths,
                              size_t      max_results)
{
    if (!workspace_root || !workspace_root[0] || !out_paths || max_results == 0) {
        return 0;
    }
    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        return 0;
    }
    file_cand_t* cands = NULL;
    size_t       cnt = 0;
    size_t       cap = 0;
    if (!scan_files_rg(root_real, query, &cands, &cnt, &cap, 2000)) {
        for (size_t i = 0; i < cnt; i++) {
            free(cands[i].path);
        }
        cnt = 0;
        scan_files_walk(root_real, root_real, 1, query, &cands, &cnt, &cap, 2000);
    }
    if (cnt > 1) {
        qsort(cands, cnt, sizeof(file_cand_t), cmp_file_cand);
    }
    size_t take = cnt < max_results ? cnt : max_results;
    for (size_t i = 0; i < take; i++) {
        out_paths[i] = cands[i].path;
    }
    for (size_t i = take; i < cnt; i++) {
        free(cands[i].path);
    }
    free(cands);
    return take;
}

/* -------------------------------------------------------------------------- */
/* Persistent input history (~/.pico-agent/history.jsonl)                     */
/* -------------------------------------------------------------------------- */

static bool
get_history_path(char* out, size_t cap)
{
    const char* env_file = getenv("PICO_AGENT_HISTORY_FILE");
    if (env_file && env_file[0]) {
        return snprintf(out, cap, "%s", env_file) < (int)cap;
    }
    const char* env_sdir = getenv("PICO_AGENT_SESSION_DIR");
    if (env_sdir && env_sdir[0]) {
        return snprintf(out, cap, "%s/history.jsonl", env_sdir) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent/history.jsonl", home) < (int)cap;
    }
    return snprintf(out, cap, "/tmp/pico-agent-history.jsonl") < (int)cap;
}

size_t
pico_cli_history_load(char** out_items, size_t max_items)
{
    if (!out_items || max_items == 0) {
        return 0;
    }
    char path[PATH_MAX];
    if (!get_history_path(path, sizeof(path))) {
        return 0;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return 0;
    }
    size_t cap = max_items;
    char** ring = (char**)calloc(cap, sizeof(char*));
    if (!ring) {
        fclose(fp);
        return 0;
    }
    size_t count = 0;
    char*  line = NULL;
    size_t lcap = 0;
    ssize_t n;
    while ((n = getline(&line, &lcap, fp)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        if (n == 0) {
            continue;
        }
        csilk_json_t* obj = csilk_json_parse(line);
        const char*   txt = obj ? csilk_json_get_string(obj, "text") : NULL;
        if (txt && txt[0]) {
            if (count > 0 && strcmp(ring[(count - 1) % cap], txt) == 0) {
                csilk_json_free(obj);
                continue;
            }
            size_t slot = count % cap;
            free(ring[slot]);
            ring[slot] = strdup(txt);
            if (ring[slot]) {
                count++;
            }
        }
        csilk_json_free(obj);
    }
    free(line);
    fclose(fp);

    size_t take = count < cap ? count : cap;
    size_t start = count > cap ? (count - cap) : 0;
    for (size_t i = 0; i < take; i++) {
        out_items[i] = ring[(start + i) % cap];
        ring[(start + i) % cap] = NULL;
    }
    for (size_t i = 0; i < cap; i++) {
        free(ring[i]);
    }
    free(ring);
    return take;
}

int
pico_cli_history_append(const char* line)
{
    if (!line || !line[0]) {
        return 0;
    }
    char path[PATH_MAX];
    if (!get_history_path(path, sizeof(path))) {
        return -1;
    }
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", path);
    char* slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        (void)ensure_dir_recursive(dir, 0700);
    }
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_string(obj, "text", line);
    size_t jlen = 0;
    char*  json = csilk_json_serialize(obj, &jlen);
    csilk_json_free(obj);
    if (!json || jlen == 0) {
        free(json);
        return -1;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) {
        free(json);
        return -1;
    }
    (void)flock(fd, LOCK_EX);
    ssize_t w1 = write(fd, json, jlen);
    ssize_t w2 = write(fd, "\n", 1);
    (void)flock(fd, LOCK_UN);
    close(fd);
    free(json);
    return (w1 == (ssize_t)jlen && w2 == 1) ? 0 : -1;
}

/* -------------------------------------------------------------------------- */
/* Formatting, git summary, export, OSC52, model/provider checks              */
/* -------------------------------------------------------------------------- */

void
pico_cli_git_summary(const char* workspace_root,
                     char*       branch_out,
                     size_t      branch_cap,
                     int*        dirty_count_out)
{
    if (branch_out && branch_cap > 0) {
        branch_out[0] = '\0';
    }
    if (dirty_count_out) {
        *dirty_count_out = 0;
    }
    if (!workspace_root || !workspace_root[0]) {
        return;
    }
    char* br = NULL;
    char* st = NULL;
    coding_get_git_diff(workspace_root, &br, &st, NULL);
    if (branch_out && branch_cap > 0 && br) {
        snprintf(branch_out, branch_cap, "%s", br);
    }
    if (dirty_count_out && st && st[0]) {
        int         dirty = 0;
        const char* p = st;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t      len = nl ? (size_t)(nl - p) : strlen(p);
            if (len > 0) {
                dirty++;
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        *dirty_count_out = dirty;
    }
    free(br);
    free(st);
}

void
pico_cli_git_head_short(const char* workspace_root, char* out_sha, size_t cap)
{
    if (out_sha && cap > 0) {
        out_sha[0] = '\0';
    }
    if (!workspace_root || !workspace_root[0] || !out_sha || cap < 2) {
        return;
    }
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char* const argv[] = {(char*)"git",
                              (char*)"-C",
                              (char*)workspace_root,
                              (char*)"rev-parse",
                              (char*)"--short=12",
                              (char*)"HEAD",
                              NULL};
        execvp("git", argv);
        _exit(127);
    }
    close(pfd[1]);
    if (pid > 0) {
        char    buf[64] = {0};
        ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
        close(pfd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        if (n > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                             buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
                buf[--n] = '\0';
            }
            snprintf(out_sha, cap, "%s", buf);
        }
    } else {
        close(pfd[0]);
    }
}

void
pico_cli_format_tool_call(const char* name,
                          const char* args_json,
                          char*       out,
                          size_t      cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    const char*   nm = (name && name[0]) ? name : "tool";
    csilk_json_t* args = (args_json && args_json[0]) ? csilk_json_parse(args_json) : NULL;
    if (!args || !csilk_json_is_object(args)) {
        csilk_json_free(args);
        snprintf(out, cap, "%s", args_json ? args_json : "");
        return;
    }

    if (strcmp(nm, "read_file") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        int64_t     sl = db_get_int(args, "start_line");
        int64_t     el = db_get_int(args, "end_line");
        if (sl > 0 && el >= sl) {
            snprintf(out, cap, "%s:%lld-%lld", path ? path : "", (long long)sl, (long long)el);
        } else if (sl > 0) {
            snprintf(out, cap, "%s:%lld+", path ? path : "", (long long)sl);
        } else {
            snprintf(out, cap, "%s", path ? path : "");
        }
    } else if (strcmp(nm, "list_dir") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        snprintf(out, cap, "%s", (path && path[0]) ? path : ".");
    } else if (strcmp(nm, "file_outline") == 0) {
        const csilk_json_t* paths = csilk_json_get_array(args, "paths");
        size_t              pn = paths ? csilk_json_array_size(paths) : 0;
        if (pn > 0) {
            snprintf(out, cap, "%zu file(s)", pn);
        } else {
            const char* p = csilk_json_get_string(args, "path");
            snprintf(out, cap, "%s", (p && p[0]) ? p : "");
        }
    } else if (strcmp(nm, "search_files") == 0) {
        const char* pat = csilk_json_get_string(args, "pattern");
        const char* path = csilk_json_get_string(args, "path");
        const char* glob = csilk_json_get_string(args, "glob");
        if (glob && glob[0]) {
            snprintf(out,
                     cap,
                     "\"%s\" in %s (%s)",
                     pat ? pat : "",
                     (path && path[0]) ? path : ".",
                     glob);
        } else {
            snprintf(out,
                     cap,
                     "\"%s\" in %s",
                     pat ? pat : "",
                     (path && path[0]) ? path : ".");
        }
    } else if (strcmp(nm, "apply_patch") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        snprintf(out, cap, "%s", path ? path : "");
    } else if (strcmp(nm, "shell_exec") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        snprintf(out, cap, "$ %s", cmd ? cmd : "");
    } else if (strcmp(nm, "run_checks") == 0) {
        const csilk_json_t* cmds = csilk_json_get_array(args, "commands");
        size_t              cn = cmds ? csilk_json_array_size(cmds) : 0;
        snprintf(out, cap, "%zu check(s)", cn);
    } else if (strcmp(nm, "shell_start") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        snprintf(out, cap, "bg$ %s", cmd ? cmd : "");
    } else if (strcmp(nm, "shell_poll") == 0) {
        const char* pid = csilk_json_get_string(args, "proc_id");
        const char* sin = csilk_json_get_string(args, "stdin_data");
        if (sin && sin[0]) {
            snprintf(out, cap, "%s (stdin)", pid ? pid : "");
        } else {
            snprintf(out, cap, "%s", pid ? pid : "");
        }
    } else if (strcmp(nm, "shell_stop") == 0) {
        const char* pid = csilk_json_get_string(args, "proc_id");
        snprintf(out, cap, "%s", pid ? pid : "");
    } else if (strcmp(nm, "view_image") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        snprintf(out, cap, "%s", path ? path : "");
    } else if (strcmp(nm, "delegate_task") == 0 || strcmp(nm, "spawn_agent") == 0) {
        const char* task = csilk_json_get_string(args, "task");
        const char* role = csilk_json_get_string(args, "role");
        const char* mode = csilk_json_get_string(args, "mode");
        snprintf(out,
                 cap,
                 "[%s%s%s] %.120s",
                 (role && role[0]) ? role : "default",
                 (mode && mode[0]) ? "/" : "",
                 (mode && mode[0]) ? mode : "",
                 task ? task : "");
    } else if (strcmp(nm, "send_to_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        const char* msg = csilk_json_get_string(args, "message");
        snprintf(out, cap, "%s: %.100s", aid ? aid : "", msg ? msg : "");
    } else if (strcmp(nm, "wait_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        if (aid && aid[0]) {
            snprintf(out, cap, "%s", aid);
        } else {
            csilk_json_t* ids = csilk_json_get_array(args, "agent_ids");
            size_t        cnt = (ids && csilk_json_is_array(ids)) ? csilk_json_array_size(ids) : 0;
            snprintf(out, cap, cnt > 0 ? "%zu agent(s)" : "all agents", cnt);
        }
    } else if (strcmp(nm, "list_agents") == 0) {
        bool inc = csilk_json_get_bool(args, "include_defs") != 0;
        snprintf(out, cap, "%s", inc ? "with defs" : "");
    } else if (strcmp(nm, "close_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        bool        co = csilk_json_get_bool(args, "cancel_only") != 0;
        snprintf(out, cap, "%s%s", aid ? aid : "", co ? " (cancel)" : "");
    } else if (strcmp(nm, "web_search") == 0) {
        const char* q = csilk_json_get_string(args, "query");
        snprintf(out, cap, "\"%s\"", q ? q : "");
    } else if (strcmp(nm, "fetch_webpage") == 0) {
        const char* url = csilk_json_get_string(args, "url");
        snprintf(out, cap, "%s", url ? url : "");
    } else {
        snprintf(out, cap, "%s", args_json ? args_json : "");
    }

    csilk_json_free(args);
}

void
pico_cli_format_tool_result(const char* name,
                            const char* result_json,
                            char*       out,
                            size_t      cap,
                            bool*       out_is_err)
{
    if (out_is_err) {
        *out_is_err = false;
    }
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!result_json || !result_json[0]) {
        return;
    }

    csilk_json_t* obj = csilk_json_parse(result_json);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        snprintf(out, cap, "%zu bytes", strlen(result_json));
        return;
    }

    const char* err_s = csilk_json_get_string(obj, "error");
    if (err_s && err_s[0]) {
        if (out_is_err) {
            *out_is_err = true;
        }
        const char* reason = csilk_json_get_string(obj, "reason");
        const char* feedback = csilk_json_get_string(obj, "feedback");
        const char* extra = (reason && reason[0]) ? reason : feedback;
        if (extra && extra[0]) {
            snprintf(out, cap, "%s: %s", err_s, extra);
        } else {
            snprintf(out, cap, "%s", err_s);
        }
        csilk_json_free(obj);
        return;
    }

    const char* nm = name ? name : "";
    if (strcmp(nm, "read_file") == 0) {
        int64_t sl = db_get_int(obj, "start_line");
        int64_t el = db_get_int(obj, "end_line");
        int64_t tot = db_get_int(obj, "total_lines");
        bool    tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out,
                 cap,
                 "lines %lld-%lld of %lld%s",
                 (long long)sl,
                 (long long)el,
                 (long long)tot,
                 tr ? " (truncated)" : "");
    } else if (strcmp(nm, "list_dir") == 0) {
        csilk_json_t* entries = csilk_json_get(obj, "entries");
        size_t        cnt = (entries && csilk_json_is_array(entries))
                                ? csilk_json_array_size(entries)
                                : 0;
        bool          tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out, cap, "%zu entries%s", cnt, tr ? " (truncated)" : "");
    } else if (strcmp(nm, "file_outline") == 0) {
        int64_t cnt = db_get_int(obj, "count");
        snprintf(out, cap, "%lld file(s) outlined", (long long)cnt);
    } else if (strcmp(nm, "search_files") == 0) {
        csilk_json_t* matches = csilk_json_get(obj, "matches");
        size_t        cnt = (matches && csilk_json_is_array(matches))
                                ? csilk_json_array_size(matches)
                                : 0;
        bool          tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out, cap, "%zu matches%s", cnt, tr ? " (truncated)" : "");
    } else if (strcmp(nm, "apply_patch") == 0) {
        int64_t add = db_get_int(obj, "lines_added");
        int64_t rem = db_get_int(obj, "lines_removed");
        bool    cr = (csilk_json_get_bool(obj, "created") != 0);
        snprintf(out,
                 cap,
                 "+%lld -%lld lines%s",
                 (long long)add,
                 (long long)rem,
                 cr ? " (created)" : "");
    } else if (strcmp(nm, "run_checks") == 0) {
        int64_t p = db_get_int(obj, "passed");
        int64_t f = db_get_int(obj, "failed");
        int64_t sk = db_get_int(obj, "skipped");
        bool    cn = (csilk_json_get_bool(obj, "cancelled") != 0);
        if ((f > 0 || cn) && out_is_err) {
            *out_is_err = true;
        }
        snprintf(out,
                 cap,
                 "%lld passed, %lld failed%s%s",
                 (long long)p,
                 (long long)f,
                 sk > 0 ? ", skipped" : "",
                 cn ? " (cancelled)" : "");
    } else if (strcmp(nm, "shell_exec") == 0) {
        int64_t ec = db_get_int(obj, "exit_code");
        bool    to = (csilk_json_get_bool(obj, "timed_out") != 0);
        bool    cn = (csilk_json_get_bool(obj, "cancelled") != 0);
        bool    tr = (csilk_json_get_bool(obj, "truncated") != 0);
        if (to || cn || ec != 0) {
            if (out_is_err) {
                *out_is_err = true;
            }
        }
        snprintf(out,
                 cap,
                 "exit %lld%s%s%s",
                 (long long)ec,
                 to ? " (timed out)" : "",
                 cn ? " (cancelled)" : "",
                 tr ? " (truncated)" : "");
    } else if (strcmp(nm, "shell_start") == 0 || strcmp(nm, "shell_poll") == 0) {
        const char* pid = csilk_json_get_string(obj, "proc_id");
        bool        run = csilk_json_as_bool(csilk_json_get(obj, "running"), false);
        int64_t     ec = db_get_int(obj, "exit_code");
        const char* output = csilk_json_get_string(obj, "output");
        if (run) {
            snprintf(out, cap, "%s running (%zu B)", pid ? pid : "", output ? strlen(output) : 0);
        } else {
            snprintf(out, cap, "%s exit %lld (%zu B)", pid ? pid : "", (long long)ec, output ? strlen(output) : 0);
        }
    } else if (strcmp(nm, "shell_stop") == 0) {
        const char* pid = csilk_json_get_string(obj, "proc_id");
        snprintf(out, cap, "%s stopped", pid ? pid : "");
    } else if (strcmp(nm, "view_image") == 0) {
        const char* an = csilk_json_get_string(obj, "analysis");
        snprintf(out, cap, "analyzed (%zu B)", an ? strlen(an) : 0);
    } else if (strcmp(nm, "delegate_task") == 0 || strcmp(nm, "spawn_agent") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        const char* st = csilk_json_get_string(obj, "status");
        int64_t     it = db_get_int(obj, "iterations");
        int64_t     tc = db_get_int(obj, "tool_calls");
        const char* mode = csilk_json_get_string(obj, "mode");
        if (st && strcmp(st, "running") == 0) {
            snprintf(out, cap, "%s %s (%s)", aid ? aid : "", st, mode ? mode : "read-only");
        } else {
            snprintf(out,
                     cap,
                     "%s%s%s · %lld turns · %lld tools",
                     aid ? aid : "",
                     aid && aid[0] ? " " : "",
                     mode ? mode : "read-only",
                     (long long)it,
                     (long long)tc);
        }
    } else if (strcmp(nm, "send_to_agent") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        const char* st = csilk_json_get_string(obj, "status");
        bool        steered = csilk_json_as_bool(csilk_json_get(obj, "steered"), false);
        snprintf(out,
                 cap,
                 "%s %s%s",
                 aid ? aid : "",
                 st ? st : "ok",
                 steered ? " (steered)" : "");
    } else if (strcmp(nm, "wait_agent") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "agents");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        bool          to = csilk_json_as_bool(csilk_json_get(obj, "timed_out"), false);
        snprintf(out, cap, "%zu agent(s)%s", cnt, to ? " (timed out)" : "");
    } else if (strcmp(nm, "list_agents") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "agents");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        snprintf(out, cap, "%zu agent(s)", cnt);
    } else if (strcmp(nm, "close_agent") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        const char* act = csilk_json_get_string(obj, "action");
        snprintf(out, cap, "%s %s", aid ? aid : "", act ? act : "closed");
    } else if (strcmp(nm, "web_search") == 0) {
        csilk_json_t* items = csilk_json_get(obj, "results");
        size_t        cnt = (items && csilk_json_is_array(items)) ? csilk_json_array_size(items) : 0;
        snprintf(out, cap, "%zu result(s)", cnt);
    } else if (strcmp(nm, "fetch_webpage") == 0) {
        const char* c = csilk_json_get_string(obj, "content");
        snprintf(out, cap, "%zu chars fetched", c ? strlen(c) : 0);
    } else {
        snprintf(out, cap, "%zu bytes", strlen(result_json));
    }

    csilk_json_free(obj);
}

int
pico_cli_export_markdown(const char*         out_path,
                         const char*         workspace_root,
                         const char*         model,
                         const csilk_json_t* history)
{
    if (!out_path || !out_path[0]) {
        return -1;
    }
    cs_buf_t sb = {0};
    cs_buf_append(&sb, "# pico-agent Session\n\n");
    if (workspace_root && workspace_root[0]) {
        cs_buf_append(&sb, "- Workspace: `");
        cs_buf_append(&sb, workspace_root);
        cs_buf_append(&sb, "`\n");
    }
    if (model && model[0]) {
        cs_buf_append(&sb, "- Model: `");
        cs_buf_append(&sb, model);
        cs_buf_append(&sb, "`\n");
    }
    cs_buf_append(&sb, "\n---\n\n");

    if (history && csilk_json_is_array(history)) {
        size_t n = csilk_json_array_size(history);
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* m = csilk_json_array_get(history, i);
            const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
            const char*   content = m ? csilk_json_get_string(m, "content") : NULL;
            if (!role) {
                continue;
            }
            if (strcmp(role, "user") == 0) {
                cs_buf_append(&sb, "## User\n\n");
            } else if (strcmp(role, "assistant") == 0) {
                cs_buf_append(&sb, "## Assistant\n\n");
            } else {
                cs_buf_append(&sb, "## ");
                cs_buf_append(&sb, role);
                cs_buf_append(&sb, "\n\n");
            }
            if (content) {
                cs_buf_append(&sb, content);
            }
            cs_buf_append(&sb, "\n\n");
        }
    }

    int rc = write_file_atomic_mode(out_path, sb.data ? sb.data : "", sb.len, 0644);
    free(sb.data);
    return rc;
}

void
pico_cli_osc52_copy(const char* text, size_t len)
{
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!text || len == 0) {
        return;
    }
    if (len > PICO_OSC52_MAX_BYTES) {
        len = PICO_OSC52_MAX_BYTES;
    }
    size_t   b64_len = ((len + 2) / 3) * 4;
    char*    buf = (char*)malloc(b64_len + 32);
    if (!buf) {
        return;
    }
    size_t pos = 0;
    memcpy(buf + pos, "\x1b]52;c;", 7);
    pos += 7;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = ((unsigned)(unsigned char)text[i]) << 16;
        if (i + 1 < len) {
            v |= ((unsigned)(unsigned char)text[i + 1]) << 8;
        }
        if (i + 2 < len) {
            v |= (unsigned)(unsigned char)text[i + 2];
        }
        buf[pos++] = k_b64[(v >> 18) & 0x3F];
        buf[pos++] = k_b64[(v >> 12) & 0x3F];
        buf[pos++] = (i + 1 < len) ? k_b64[(v >> 6) & 0x3F] : '=';
        buf[pos++] = (i + 2 < len) ? k_b64[v & 0x3F] : '=';
    }
    buf[pos++] = '\x07';
    ssize_t ignored = write(STDOUT_FILENO, buf, pos);
    (void)ignored;
    free(buf);
}

size_t
pico_cli_estimate_history_tokens(const csilk_json_t* history)
{
    return coding_compact_estimate_history_tokens(history);
}

void
pico_cli_format_models_list(const char* active_provider,
                            const char* active_model,
                            char*       out,
                            size_t      cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    ai_config_t* cfg = ai_config_acquire();
    if (!cfg || cfg->provider_count <= 0) {
        if (cfg) {
            ai_config_release(cfg);
        }
        snprintf(out, cap, "No AI providers configured.");
        return;
    }

    const char* eff_prov = (active_provider && active_provider[0])
                               ? active_provider
                               : cfg->default_provider;
    const char* eff_model = (active_model && active_model[0])
                                ? active_model
                                : cfg->default_model;

    cs_buf_t sb = {0};
    cs_buf_append(&sb, "Configured providers & models:\n");
    for (int i = 0; i < cfg->provider_count; i++) {
        const ai_provider_t* p = &cfg->providers[i];
        bool                 is_p = (eff_prov && strcmp(p->id, eff_prov) == 0);
        char                 hdr[256];
        snprintf(hdr,
                 sizeof(hdr),
                 "  %s %s (%s)\n",
                 is_p ? "*" : " ",
                 p->id,
                 ai_provider_resolve_driver(p));
        cs_buf_append(&sb, hdr);
        for (int j = 0; j < p->model_count; j++) {
            const char* m = p->models[j];
            if (!m || !m[0]) {
                continue;
            }
            bool is_m = is_p && eff_model && strcmp(m, eff_model) == 0;
            char line[256];
            snprintf(line, sizeof(line), "      %s %s/%s\n", is_m ? "*" : "-", p->id, m);
            cs_buf_append(&sb, line);
        }
    }
    ai_config_release(cfg);

    snprintf(out, cap, "%s", sb.data ? sb.data : "");
    free(sb.data);
}

bool
pico_cli_check_provider_ready(const char* provider_override,
                              char*       out_provider,
                              size_t      prov_cap,
                              char*       out_model,
                              size_t      model_cap,
                              char*       out_warn,
                              size_t      warn_cap)
{
    if (out_provider && prov_cap > 0) {
        out_provider[0] = '\0';
    }
    if (out_model && model_cap > 0) {
        out_model[0] = '\0';
    }
    if (out_warn && warn_cap > 0) {
        out_warn[0] = '\0';
    }

    ai_config_t* cfg = ai_config_acquire();
    if (!cfg) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "No AI config loaded. Create config/ai.json or ~/.pico-agent/ai.json, or pass --config.");
        }
        return false;
    }

    ai_provider_t* prov = NULL;
    if (provider_override && provider_override[0]) {
        prov = ai_config_find_provider(cfg, provider_override);
    }
    if (!prov) {
        prov = ai_config_default_provider(cfg);
    }
    if (!prov) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "Default AI provider '%s' not found in config.",
                     (provider_override && provider_override[0]) ? provider_override
                                                                 : cfg->default_provider);
        }
        ai_config_release(cfg);
        return false;
    }

    if (out_provider && prov_cap > 0) {
        snprintf(out_provider, prov_cap, "%s", prov->id);
    }
    if (out_model && model_cap > 0) {
        const char* m = cfg->default_model[0]
                            ? cfg->default_model
                            : ((prov->models && prov->model_count > 0 && prov->models[0])
                                   ? prov->models[0]
                                   : "");
        snprintf(out_model, model_cap, "%s", m);
    }

    const char* dname = ai_provider_resolve_driver(prov);
    bool        is_ollama = (strcmp(dname, "ollama") == 0);
    char        key_buf[512] = {0};
    bool        has_key = (ai_provider_resolve_api_key(prov, key_buf, sizeof(key_buf)) == 0);
    explicit_bzero(key_buf, sizeof(key_buf));

    ai_config_release(cfg);

    if (!has_key && !is_ollama) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "Provider '%s' has no API key configured. Set AI_API_KEY env var or api_key in ai.json.",
                     prov->id);
        }
        return false;
    }
    return true;
}

void
pico_cli_fire_notify(const char* notify_cmd,
                     const char* session_id,
                     const char* workspace_root,
                     const char* status,
                     int         total_tokens,
                     const char* last_message,
                     bool        wait_bounded)
{
    if (!notify_cmd || !notify_cmd[0]) {
        return;
    }
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_string(obj, "event", "turn_complete");
    csilk_json_add_string(obj, "session_id", session_id ? session_id : "");
    csilk_json_add_string(obj, "workspace", workspace_root ? workspace_root : "");
    csilk_json_add_string(obj, "status", status ? status : "ok");
    csilk_json_add_number(obj, "total_tokens", (double)total_tokens);
    char snip[513] = {0};
    if (last_message && last_message[0]) {
        size_t len = strlen(last_message);
        if (len > 512) {
            len = 512;
            while (len > 0 && ((unsigned char)last_message[len] & 0xC0) == 0x80) {
                len--;
            }
        }
        memcpy(snip, last_message, len);
        snip[len] = '\0';
    }
    csilk_json_add_string(obj, "last_message", snip);
    char* payload = csilk_json_serialize(obj, NULL);
    csilk_json_free(obj);
    if (!payload) {
        return;
    }

    char cmd_copy[512];
    snprintf(cmd_copy, sizeof(cmd_copy), "%s", notify_cmd);

    pid_t pid = fork();
    if (pid == 0) {
        (void)setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execl("/bin/sh", "sh", "-c", cmd_copy, "pico-notify", payload, (char*)NULL);
        _exit(127);
    }
    free(payload);

    if (pid > 0 && wait_bounded) {
        int st = 0;
        for (int i = 0; i < 30; i++) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || w < 0) {
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L};
            nanosleep(&ts, NULL);
        }
    }
}
