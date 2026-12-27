/**
 * @file coding_edit_history.c
 * @brief Bounded per-file content snapshot history and stale-patch rebase.
 */
#include "services/ai/coding/context/coding_edit_history.h"
#include "services/ai/coding/context/coding_edit_history_priv.h"
#include "services/ai/coding/tools/coding_tools_diff.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EH_MAX_VERSIONS_PER_FILE 32
#define EH_MAX_FILES 128
#define EH_MAX_SNAPSHOT_BYTES (2u * 1024u * 1024u)
#define EH_MAX_TOTAL_BYTES (16u * 1024u * 1024u)
#define EH_REBASE_TRIES 12

typedef struct {
    char*    data;
    size_t   len;
    uint64_t seq;
} eh_snapshot_t;

typedef struct {
    char*         path;
    eh_snapshot_t snaps[EH_MAX_VERSIONS_PER_FILE];
    size_t        count; /* oldest at 0, newest at count-1 */
    uint64_t      last_used;
} eh_file_t;

static pthread_mutex_t s_eh_mutex = PTHREAD_MUTEX_INITIALIZER;
static eh_file_t       s_eh_files[EH_MAX_FILES];
static size_t          s_eh_file_count = 0;
static size_t          s_eh_total_bytes = 0;
static uint64_t        s_eh_seq = 0;

static void
eh_drop_snapshot(eh_file_t* f, size_t idx)
{
    if (!f || idx >= f->count) {
        return;
    }
    if (s_eh_total_bytes >= f->snaps[idx].len) {
        s_eh_total_bytes -= f->snaps[idx].len;
    } else {
        s_eh_total_bytes = 0;
    }
    free(f->snaps[idx].data);
    for (size_t k = idx; k + 1 < f->count; k++) {
        f->snaps[k] = f->snaps[k + 1];
    }
    f->count--;
    memset(&f->snaps[f->count], 0, sizeof(f->snaps[f->count]));
}

static void
eh_drop_file(size_t idx)
{
    if (idx >= s_eh_file_count) {
        return;
    }
    eh_file_t* f = &s_eh_files[idx];
    while (f->count > 0) {
        eh_drop_snapshot(f, f->count - 1);
    }
    free(f->path);
    for (size_t k = idx; k + 1 < s_eh_file_count; k++) {
        s_eh_files[k] = s_eh_files[k + 1];
    }
    s_eh_file_count--;
    memset(&s_eh_files[s_eh_file_count], 0, sizeof(s_eh_files[s_eh_file_count]));
}

/* Evict the globally oldest snapshot until enough bytes are available. */
static void
eh_evict_bytes(size_t need)
{
    while (s_eh_total_bytes + need > EH_MAX_TOTAL_BYTES && s_eh_file_count > 0) {
        size_t   best_file = s_eh_file_count;
        size_t   best_idx = 0;
        uint64_t best_seq = UINT64_MAX;
        for (size_t fi = 0; fi < s_eh_file_count; fi++) {
            for (size_t si = 0; si < s_eh_files[fi].count; si++) {
                if (s_eh_files[fi].snaps[si].seq < best_seq) {
                    best_seq = s_eh_files[fi].snaps[si].seq;
                    best_file = fi;
                    best_idx = si;
                }
            }
        }
        if (best_file >= s_eh_file_count) {
            break;
        }
        eh_drop_snapshot(&s_eh_files[best_file], best_idx);
        if (s_eh_files[best_file].count == 0) {
            eh_drop_file(best_file);
        }
    }
}

static eh_file_t*
eh_find_or_create(const char* path)
{
    for (size_t i = 0; i < s_eh_file_count; i++) {
        if (s_eh_files[i].path && strcmp(s_eh_files[i].path, path) == 0) {
            return &s_eh_files[i];
        }
    }
    if (s_eh_file_count >= EH_MAX_FILES) {
        size_t lru = 0;
        for (size_t i = 1; i < s_eh_file_count; i++) {
            if (s_eh_files[i].last_used < s_eh_files[lru].last_used) {
                lru = i;
            }
        }
        eh_drop_file(lru);
    }
    eh_file_t* f = &s_eh_files[s_eh_file_count];
    memset(f, 0, sizeof(*f));
    f->path = strdup(path);
    if (!f->path) {
        return NULL;
    }
    s_eh_file_count++;
    return f;
}

void
coding_edit_history_record(const char* path, const char* content, size_t len)
{
    if (!path || !path[0] || !content || len > EH_MAX_SNAPSHOT_BYTES) {
        return;
    }
    pthread_mutex_lock(&s_eh_mutex);
    eh_file_t* f = eh_find_or_create(path);
    if (!f) {
        pthread_mutex_unlock(&s_eh_mutex);
        return;
    }
    if (f->count > 0) {
        eh_snapshot_t* last = &f->snaps[f->count - 1];
        if (last->len == len && (len == 0 || memcmp(last->data, content, len) == 0)) {
            f->last_used = ++s_eh_seq;
            pthread_mutex_unlock(&s_eh_mutex);
            return;
        }
    }
    eh_evict_bytes(len);
    if (f->count >= EH_MAX_VERSIONS_PER_FILE) {
        eh_drop_snapshot(f, 0);
    }
    char* copy = (char*)malloc(len + 1);
    if (!copy) {
        pthread_mutex_unlock(&s_eh_mutex);
        return;
    }
    if (len > 0) {
        memcpy(copy, content, len);
    }
    copy[len] = '\0';
    uint64_t seq = ++s_eh_seq;
    f->snaps[f->count].data = copy;
    f->snaps[f->count].len = len;
    f->snaps[f->count].seq = seq;
    f->count++;
    f->last_used = seq;
    s_eh_total_bytes += len;
    pthread_mutex_unlock(&s_eh_mutex);
}

void
coding_edit_history_clear(void)
{
    pthread_mutex_lock(&s_eh_mutex);
    while (s_eh_file_count > 0) {
        eh_drop_file(s_eh_file_count - 1);
    }
    s_eh_total_bytes = 0;
    s_eh_seq = 0;
    pthread_mutex_unlock(&s_eh_mutex);
}

bool
coding_edit_history_rebase(const char* path,
                           const char* current_content,
                           size_t      current_len,
                           const char* patch_text,
                           char**      out_new,
                           size_t*     out_len,
                           char*       info,
                           size_t      info_sz)
{
    if (info && info_sz > 0) {
        info[0] = '\0';
    }
    if (!path || !path[0] || !patch_text || !out_new || !out_len) {
        return false;
    }
    if (!current_content) {
        current_content = "";
        current_len = 0;
    }
    *out_new = NULL;
    *out_len = 0;

    struct {
        char*  data;
        size_t len;
    } candidates[EH_REBASE_TRIES];
    size_t cand_count = 0;

    pthread_mutex_lock(&s_eh_mutex);
    eh_file_t* f = NULL;
    for (size_t i = 0; i < s_eh_file_count; i++) {
        if (s_eh_files[i].path && strcmp(s_eh_files[i].path, path) == 0) {
            f = &s_eh_files[i];
            break;
        }
    }
    if (f) {
        for (size_t k = f->count; k > 0 && cand_count < EH_REBASE_TRIES; k--) {
            eh_snapshot_t* sn = &f->snaps[k - 1];
            if (sn->len == current_len &&
                (sn->len == 0 || memcmp(sn->data, current_content, current_len) == 0)) {
                continue;
            }
            char* cp = (char*)malloc(sn->len + 1);
            if (!cp) {
                break;
            }
            if (sn->len > 0) {
                memcpy(cp, sn->data, sn->len);
            }
            cp[sn->len] = '\0';
            candidates[cand_count].data = cp;
            candidates[cand_count].len = sn->len;
            cand_count++;
        }
        f->last_used = ++s_eh_seq;
    }
    pthread_mutex_unlock(&s_eh_mutex);

    bool ok = false;
    for (size_t i = 0; i < cand_count && !ok; i++) {
        char*  theirs = NULL;
        size_t theirs_len = 0;
        char   err[256] = {0};
        int    rc = coding_diff_apply_unified_internal(candidates[i].data,
                                                       patch_text,
                                                       &theirs,
                                                       &theirs_len,
                                                       err,
                                                       sizeof(err));
        if (rc == 0 && theirs) {
            char*  merged = NULL;
            size_t merged_len = 0;
            if (coding_edit_history_merge3(candidates[i].data,
                                           candidates[i].len,
                                           current_content,
                                           current_len,
                                           theirs,
                                           theirs_len,
                                           &merged,
                                           &merged_len)) {
                *out_new = merged;
                *out_len = merged_len;
                if (info && info_sz > 0) {
                    snprintf(info, info_sz, "rebased onto earlier snapshot (%zu bytes)", candidates[i].len);
                }
                ok = true;
            }
            free(theirs);
        }
        free(candidates[i].data);
        candidates[i].data = NULL;
    }
    for (size_t i = 0; i < cand_count; i++) {
        free(candidates[i].data);
    }
    if (!ok && info && info_sz > 0) {
        info[0] = '\0';
    }
    return ok;
}

bool
coding_edit_history_apply_patch(const char* path,
                                const char* current_content,
                                size_t      current_len,
                                const char* patch_text,
                                char**      out_new,
                                size_t*     out_len,
                                bool*       out_rebased,
                                char*       err_buf,
                                size_t      err_cap)
{
    if (out_rebased) {
        *out_rebased = false;
    }
    if (!current_content) {
        current_content = "";
        current_len = 0;
    }
    char err[256] = {0};
    int  rc = coding_diff_apply_unified_internal(
        current_content, patch_text, out_new, out_len, err, sizeof(err));
    if (rc == 0 && out_new && *out_new) {
        return true;
    }
    if (out_new) {
        *out_new = NULL;
    }
    if (out_len) {
        *out_len = 0;
    }
    char   info[256] = {0};
    bool   rebased = coding_edit_history_rebase(
        path, current_content, current_len, patch_text, out_new, out_len, info, sizeof(info));
    if (rebased) {
        if (out_rebased) {
            *out_rebased = true;
        }
        return true;
    }
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", err[0] ? err : "patch failed to apply");
    }
    return false;
}
