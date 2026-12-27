#include "cli/session/coding_session_priv.h"

#include "cli/session/coding_session_store.h"
#include "application/ai/config_provider.h"
#include "common/db.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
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

void
pico_cs_buf_append_n(pico_cs_buf_t* b, const char* s, size_t n)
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

void
pico_cs_buf_append(pico_cs_buf_t* b, const char* s)
{
    if (s) {
        pico_cs_buf_append_n(b, s, strlen(s));
    }
}

int
pico_cs_ensure_dir_recursive(const char* dir_path, mode_t mode)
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

int
pico_cs_write_file_atomic_mode(const char* path, const char* data, size_t len, mode_t mode)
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

char*
pico_cs_read_file_limited(const char* path, size_t max_bytes, size_t* out_len, bool* out_truncated)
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

bool
pico_cs_get_session_dir(char* out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    const char* env_dir = getenv("PICO_AGENT_SESSION_DIR");
    if (env_dir && env_dir[0]) {
        return snprintf(out, cap, "%s", env_dir) < (int)cap;
    }
    const char* pico_home = getenv("PICO_AGENT_HOME");
    if (pico_home && pico_home[0]) {
        return snprintf(out, cap, "%s/sessions", pico_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent/sessions", home) < (int)cap;
    }
    return snprintf(out, cap, "/tmp/pico-agent-sessions") < (int)cap;
}

bool
pico_cli_session_get_dir(char* out, size_t cap)
{
    return pico_cs_get_session_dir(out, cap);
}

bool
pico_cli_session_is_safe_id(const char* id)
{
    return pico_cs_is_safe_session_id(id);
}

bool
pico_cs_is_safe_session_id(const char* id)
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

void
pico_cs_derive_session_title(const csilk_json_t* history, char* out, size_t cap)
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

csilk_json_t*
pico_cs_clone_json_array_mutable(const csilk_json_t* arr)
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
pico_cs_save_unlocked(const pico_cli_session_meta_t* meta, const csilk_json_t* history)
{
    if (!meta || !pico_cs_is_safe_session_id(meta->id)) {
        return -1;
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
        return -1;
    }
    if (pico_cs_ensure_dir_recursive(dir, 0700) != 0) {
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
        pico_cs_derive_session_title(history, title_buf, sizeof(title_buf));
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
    if (meta->prompt_tokens > 0) {
        csilk_json_add_number(root, "prompt_tokens", (double)meta->prompt_tokens);
    }
    if (meta->completion_tokens > 0) {
        csilk_json_add_number(root, "completion_tokens", (double)meta->completion_tokens);
    }
    if (meta->cached_tokens > 0) {
        csilk_json_add_number(root, "cached_tokens", (double)meta->cached_tokens);
    }
    if (meta->reasoning_tokens > 0) {
        csilk_json_add_number(root, "reasoning_tokens", (double)meta->reasoning_tokens);
    }
    if (meta->last_response_id[0]) {
        csilk_json_add_string(root, "last_response_id", meta->last_response_id);
    }
    if (meta->worktree_base_repo[0]) {
        csilk_json_add_string(root, "worktree_base_repo", meta->worktree_base_repo);
    }
    if (meta->worktree_name[0]) {
        csilk_json_add_string(root, "worktree_name", meta->worktree_name);
    }
    csilk_json_add_number(root, "compact_count", (double)meta->compact_count);
    csilk_json_add_number(root, "last_prompt_tokens", (double)meta->last_prompt_tokens);
    csilk_json_add_number(root, "total_cost", meta->total_cost);
    csilk_json_t* hcopy = pico_cs_clone_json_array_mutable(history);
    csilk_json_add_array(root, "messages", hcopy);

    size_t len = 0;
    char*  json = csilk_json_serialize(root, &len);
    csilk_json_free(root);
    if (!json) {
        return -1;
    }

    int rc = pico_cs_write_file_atomic_mode(path, json, len, 0600);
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
pico_cli_session_save(const pico_cli_session_meta_t* meta, const csilk_json_t* history)
{
    if (!meta || !pico_cs_is_safe_session_id(meta->id)) {
        return -1;
    }
    if (pico_cli_store_ready()) {
        /* SQLite store is authoritative: never fall back to JSON once ready. */
        return pico_cli_store_save(meta, history);
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
        return -1;
    }
    if (pico_cs_ensure_dir_recursive(dir, 0700) != 0) {
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s.json", dir, meta->id) >= (int)sizeof(path)) {
        return -1;
    }
    int lfd = pico_cs_lock_path(path, true);
    int rc = pico_cs_save_unlocked(meta, history);
    pico_cs_unlock_path(lfd);
    return rc;
}

