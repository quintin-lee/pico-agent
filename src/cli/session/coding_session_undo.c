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

#define PICO_UNDO_FILE_MAX_BYTES (8 * 1024 * 1024)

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

    pico_cs_buf_t sb = {0};
    if (rrc == 0 && changed_list && changed_list[0]) {
        char* save = NULL;
        for (char* ln = strtok_r(changed_list, "\r\n", &save); ln; ln = strtok_r(NULL, "\r\n", &save)) {
            if (!ln[0]) {
                continue;
            }
            if (sb.len > 0) {
                pico_cs_buf_append(&sb, ", ");
            }
            pico_cs_buf_append(&sb, ln);
            restored++;
        }
    } else if (rrc == 0 && restored == 0) {
        restored = 1;
        pico_cs_buf_append(&sb, "workspace snapshot");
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
    pico_cs_buf_t sb = {0};
    if (turn.is_git_snapshot && turn.ghost_tree[0] && turn.workspace_root[0]) {
        char gsum[1024] = {0};
        int  gr = git_restore_ghost_tree(turn.workspace_root, turn.ghost_tree, gsum, sizeof(gsum));
        if (gr >= 0) {
            restored = gr;
            ghost_restored = (gr > 0);
            if (gsum[0]) {
                pico_cs_buf_append(&sb, gsum);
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
                (void)pico_cs_ensure_dir_recursive(dir_copy, 0755);
            }
            ok = (pico_cs_write_file_atomic_mode(
                      f->abs_path, f->content ? f->content : "", f->content_len, f->mode) == 0);
        } else {
            if (unlink(f->abs_path) == 0 || errno == ENOENT) {
                ok = true;
            }
        }
        if (ok) {
            if (restored > 0) {
                pico_cs_buf_append(&sb, ", ");
            }
            pico_cs_buf_append(&sb, f->rel_path ? f->rel_path : f->abs_path);
            if (!f->existed) {
                pico_cs_buf_append(&sb, " (deleted)");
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
    pico_cs_buf_t sb = {0};
    while (st->turn_count > target_count) {
        char   step_sum[512] = {0};
        size_t hlen = 0;
        int    n = pico_undo_pop_and_restore(st, step_sum, sizeof(step_sum), &hlen);
        if (n > 0) {
            total_restored += n;
            if (step_sum[0]) {
                if (sb.len > 0) {
                    pico_cs_buf_append(&sb, ", ");
                }
                pico_cs_buf_append(&sb, step_sum);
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

