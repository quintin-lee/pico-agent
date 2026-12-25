#include "cli/session/coding_session_undo_priv.h"

#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define PICO_UNDO_FILE_MAX_BYTES (8 * 1024 * 1024)

/* -------------------------------------------------------------------------- */
/* Undo snapshot stack                                                        */
/* -------------------------------------------------------------------------- */

void
coding_session_undo_priv_turn_free(pico_undo_turn_t* t)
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
        coding_session_undo_priv_turn_free(&st->turns[i]);
    }
    coding_session_undo_priv_turn_free(&st->pending);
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
    coding_session_undo_priv_turn_free(&st->pending);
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
    if (coding_session_undo_priv_git_capture_ghost_tree(workspace_root, sha, sizeof(sha))) {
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
        char*  bytes = pico_cs_read_file_limited(resolved, PICO_UNDO_FILE_MAX_BYTES, &flen, &trunc);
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
        size_t            ncap = (st->pending.cap == 0) ? 8 : st->pending.cap * 2;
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
        if (coding_session_undo_priv_git_capture_ghost_tree(
                st->pending.workspace_root, after_sha, sizeof(after_sha))) {
            changed = (strcmp(after_sha, st->pending.ghost_tree) != 0);
        } else if (st->pending.had_mutation) {
            changed = true;
        }
    }
    if (!changed) {
        coding_session_undo_priv_turn_free(&st->pending);
        return;
    }
    if (st->turn_count >= PICO_UNDO_MAX_TURNS) {
        coding_session_undo_priv_turn_free(&st->turns[0]);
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
    coding_session_undo_priv_turn_free(&st->pending);
    st->in_turn = false;
}
