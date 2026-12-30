#include "cli/session/coding_session_priv.h"

#include "cli/session/coding_session_store.h"
#include "application/ai/config_provider.h"
#include "common/db.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_task_ledger.h"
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

int
pico_cli_rollout_append(const char*         session_id,
                        const char*         event_type,
                        const csilk_json_t* payload)
{
    if (!session_id || !pico_cs_is_safe_session_id(session_id) || !event_type || !event_type[0]) {
        return -1;
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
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

void
pico_cs_parse_session_meta(const csilk_json_t* root, pico_cli_session_meta_t* out_meta)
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

int
pico_cs_resolve_session_file(const char* id_or_prefix, char* out_path, size_t cap)
{
    if (!id_or_prefix || !id_or_prefix[0] || !pico_cs_is_safe_session_id(id_or_prefix)) {
        return -1;
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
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
        if (nlen > 9 && strcmp(ent->d_name + nlen - 9, ".ext.json") == 0) {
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
pico_cs_load_file_unlocked(const char*              path,
                           pico_cli_session_meta_t* out_meta,
                           csilk_json_t**           out_history)
{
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
        pico_cs_parse_session_meta(root, out_meta);
    }
    if (out_history) {
        csilk_json_t* msgs = csilk_json_get(root, "messages");
        *out_history = pico_cs_clone_json_array_mutable(msgs);
    }
    csilk_json_free(root);
    return 0;
}

int
pico_cs_lock_path(const char* path, bool exclusive)
{
    if (!path || !path[0]) {
        return -1;
    }
    char lock_path[PATH_MAX + 8];
    if (snprintf(lock_path, sizeof(lock_path), "%s.lock", path) >= (int)sizeof(lock_path)) {
        return -1;
    }
    int fd = open(lock_path, O_CREAT | O_RDWR, 0600);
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
pico_cs_unlock_path(int fd)
{
    if (fd >= 0) {
        (void)flock(fd, LOCK_UN);
        close(fd);
    }
}

int
pico_cli_session_load(const char*              id_or_prefix,
                      pico_cli_session_meta_t* out_meta,
                      csilk_json_t**           out_history)
{
    if (pico_cli_store_ready()) {
        /* SQLite store is authoritative: no legacy JSON fallback once ready. */
        char* full_id = pico_cli_store_resolve_id(id_or_prefix);
        if (!full_id) {
            return -1;
        }
        int rc = pico_cli_store_load(full_id, out_meta, out_history);
        free(full_id);
        return rc;
    }
    char path[PATH_MAX];
    if (pico_cs_resolve_session_file(id_or_prefix, path, sizeof(path)) != 0) {
        return -1;
    }
    int lfd = pico_cs_lock_path(path, false);
    int rc = pico_cs_load_file_unlocked(path, out_meta, out_history);
    pico_cs_unlock_path(lfd);
    return rc;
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
    if (pico_cli_store_ready()) {
        /* SQLite store is authoritative: no legacy JSON fallback once ready. */
        char* full_id = pico_cli_store_resolve_id(id_or_prefix);
        if (!full_id) {
            return -1;
        }
        coding_compact_precompute_purge_session(full_id);
        coding_task_ledger_purge_session(full_id);
        int rc = pico_cli_store_delete(full_id);
        free(full_id);
        return rc;
    }
    char path[PATH_MAX];
    if (pico_cs_resolve_session_file(id_or_prefix, path, sizeof(path)) != 0) {
        return -1;
    }
    char dir[PATH_MAX];
    if (!pico_cs_get_session_dir(dir, sizeof(dir))) {
        return -1;
    }
    const char* base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    size_t blen = strlen(base);
    char   sid[128] = {0};
    if (blen > 5 && strcmp(base + blen - 5, ".json") == 0) {
        size_t slen = blen - 5;
        if (slen < sizeof(sid)) {
            memcpy(sid, base, slen);
            sid[slen] = '\0';
        }
    }
    int lfd = pico_cs_lock_path(path, true);
    int rc = (unlink(path) == 0) ? 0 : -1;
    if (sid[0] && pico_cs_is_safe_session_id(sid)) {
        coding_compact_precompute_purge_session(sid);
        coding_task_ledger_purge_session(sid);
        char aux[PATH_MAX + 64];
        if (snprintf(aux, sizeof(aux), "%s/%s.ext.json", dir, sid) < (int)sizeof(aux)) {
            (void)unlink(aux);
        }
        if (snprintf(aux, sizeof(aux), "%s/%s.ext.json.lock", dir, sid) < (int)sizeof(aux)) {
            (void)unlink(aux);
        }
        if (snprintf(aux, sizeof(aux), "%s/%s.rollout.jsonl", dir, sid) < (int)sizeof(aux)) {
            (void)unlink(aux);
        }
        if (snprintf(aux, sizeof(aux), "%s/%s.json.lock", dir, sid) < (int)sizeof(aux)) {
            (void)unlink(aux);
        }
    }
    pico_cs_unlock_path(lfd);
    return rc;
}

int
pico_cli_session_rename(const char* id_or_prefix, const char* new_title)
{
    if (!new_title || !new_title[0]) {
        return -1;
    }
    if (pico_cli_store_ready()) {
        /* SQLite store is authoritative: no legacy JSON fallback once ready. */
        char* full_id = pico_cli_store_resolve_id(id_or_prefix);
        if (!full_id) {
            return -1;
        }
        int rc = pico_cli_store_rename(full_id, new_title);
        free(full_id);
        return rc;
    }
    char path[PATH_MAX];
    if (pico_cs_resolve_session_file(id_or_prefix, path, sizeof(path)) != 0) {
        return -1;
    }
    int lfd = pico_cs_lock_path(path, true);
    pico_cli_session_meta_t meta;
    csilk_json_t*           hist = NULL;
    if (pico_cs_load_file_unlocked(path, &meta, &hist) != 0 || !hist) {
        csilk_json_free(hist);
        pico_cs_unlock_path(lfd);
        return -1;
    }
    snprintf(meta.title, sizeof(meta.title), "%s", new_title);
    meta.updated_at = (int64_t)time(NULL);
    meta.updated_at_ms = 0;
    int rc = pico_cs_save_unlocked(&meta, hist);
    csilk_json_free(hist);
    pico_cs_unlock_path(lfd);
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

