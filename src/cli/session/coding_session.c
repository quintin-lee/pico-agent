#include "cli/session/coding_session_priv.h"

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
    int rc = pico_cs_write_file_atomic_mode(path, json, len, 0600);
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
    if (pico_cs_ensure_dir_recursive(dir, 0700) != 0) {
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
    if ((s = csilk_json_get_string(root, "worktree_base_repo")) != NULL) {
        snprintf(out_meta->worktree_base_repo, sizeof(out_meta->worktree_base_repo), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "worktree_name")) != NULL) {
        snprintf(out_meta->worktree_name, sizeof(out_meta->worktree_name), "%s", s);
    }
    if ((s = csilk_json_get_string(root, "last_response_id")) != NULL) {
        snprintf(out_meta->last_response_id, sizeof(out_meta->last_response_id), "%s", s);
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
    out_meta->prompt_tokens = (int)db_get_int(root, "prompt_tokens");
    out_meta->completion_tokens = (int)db_get_int(root, "completion_tokens");
    out_meta->cached_tokens = (int)db_get_int(root, "cached_tokens");
    out_meta->reasoning_tokens = (int)db_get_int(root, "reasoning_tokens");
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
    char*  raw = pico_cs_read_file_limited(path, 16 * 1024 * 1024, &len, NULL);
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
        char*  raw = pico_cs_read_file_limited(full, 16 * 1024 * 1024, &raw_len, NULL);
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
        (void)pico_cs_ensure_dir_recursive(dir, 0700);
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
