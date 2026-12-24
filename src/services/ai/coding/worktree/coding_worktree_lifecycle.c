#include "services/ai/coding/worktree/coding_worktree_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int
coding_worktree_resolve_target(const char*             repo_or_wt,
                               const char*             name_or_path,
                               coding_worktree_info_t* out_info,
                               char*                   err_buf,
                               size_t                  err_cap)
{
    if (!name_or_path || !name_or_path[0]) {
        wt_set_err(err_buf, err_cap, "worktree name or path is required");
        return -1;
    }
    coding_worktree_info_t items[64];
    size_t                 cnt = 0;
    if (coding_worktree_list(repo_or_wt, items, 64, &cnt, err_buf, err_cap) != 0) {
        return -1;
    }
    char target_real[PATH_MAX] = {0};
    bool has_real = (realpath(name_or_path, target_real) != NULL);

    for (size_t i = 0; i < cnt; i++) {
        if (strcmp(items[i].name, name_or_path) == 0 ||
            strcmp(items[i].branch, name_or_path) == 0 ||
            strcmp(items[i].path, name_or_path) == 0 ||
            (has_real && target_real[0] && strcmp(items[i].path, target_real) == 0)) {
            if (out_info) {
                *out_info = items[i];
            }
            return 0;
        }
    }
    wt_set_err(err_buf, err_cap, "worktree not found");
    return -1;
}

int
wt_compute_base_commit(const coding_worktree_info_t* info, char* out_base, size_t cap)
{
    char* mb_argv[] = {(char*)"git",
                       (char*)"merge-base",
                       (char*)"HEAD",
                       (char*)info->head_commit,
                       NULL};
    if (wt_git_exec_buf(info->base_repo, mb_argv, out_base, cap, NULL, 0) == 0) {
        wt_trim_newline(out_base);
        if (out_base[0]) {
            return 0;
        }
    }
    snprintf(out_base, cap, "HEAD");
    return 0;
}

int
coding_worktree_diff(const char* repo_or_wt,
                     const char* name_or_path,
                     char**      out_diff,
                     char**      out_stat,
                     char*       err_buf,
                     size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    char base_ref[64] = "HEAD";
    (void)wt_compute_base_commit(&info, base_ref, sizeof(base_ref));

    if (out_diff) {
        *out_diff = NULL;
        char* d_argv[] = {(char*)"git", (char*)"diff", base_ref, NULL};
        if (wt_git_exec_dyn(info.path, d_argv, NULL, 0, out_diff, NULL, err_buf, err_cap, 2 * 1024 * 1024) != 0) {
            return -1;
        }
    }
    if (out_stat) {
        *out_stat = NULL;
        char* s_argv[] = {(char*)"git", (char*)"diff", (char*)"--stat", base_ref, NULL};
        if (wt_git_exec_dyn(info.path, s_argv, NULL, 0, out_stat, NULL, NULL, 0, 131072) != 0) {
            free(*out_stat);
            *out_stat = strdup("");
        }
    }
    return 0;
}

int
coding_worktree_apply(const char* repo_or_wt,
                      const char* name_or_path,
                      bool        dry_run,
                      char*       err_buf,
                      size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    if (info.is_main) {
        wt_set_err(err_buf, err_cap, "cannot apply main worktree onto itself");
        return -1;
    }
    char   base_ref[64] = "HEAD";
    (void)wt_compute_base_commit(&info, base_ref, sizeof(base_ref));
    char*  patch = NULL;
    size_t patch_len = 0;
    char*  d_argv[] = {(char*)"git", (char*)"diff", (char*)"--binary", base_ref, NULL};
    if (wt_git_exec_dyn(info.path, d_argv, NULL, 0, &patch, &patch_len, err_buf, err_cap, 8 * 1024 * 1024) != 0) {
        free(patch);
        return -1;
    }
    if (patch_len == 0) {
        free(patch);
        wt_set_err(err_buf, err_cap, "no tracked changes to apply");
        return -1;
    }
    char* chk_argv[] = {(char*)"git", (char*)"apply", (char*)"--check", (char*)"-", NULL};
    if (wt_git_exec_dyn(info.base_repo, chk_argv, patch, patch_len, NULL, NULL, err_buf, err_cap, 4096) != 0) {
        free(patch);
        return -1;
    }
    if (!dry_run) {
        char* ap_argv[] = {(char*)"git", (char*)"apply", (char*)"-", NULL};
        if (wt_git_exec_dyn(info.base_repo, ap_argv, patch, patch_len, NULL, NULL, err_buf, err_cap, 4096) != 0) {
            free(patch);
            return -1;
        }
    }
    free(patch);
    return 0;
}

int
coding_worktree_merge(const char* repo_or_wt,
                      const char* name_or_path,
                      bool        squash,
                      const char* commit_msg_or_null,
                      bool        delete_after,
                      char*       err_buf,
                      size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    if (info.is_main) {
        wt_set_err(err_buf, err_cap, "cannot merge main worktree into itself");
        return -1;
    }
    if (!info.branch[0]) {
        wt_set_err(err_buf, err_cap, "cannot merge detached worktree; create a branch or use apply");
        return -1;
    }
    char* main_st = NULL;
    char* st_chk[] = {(char*)"git", (char*)"status", (char*)"--porcelain", (char*)"-uno", NULL};
    if (wt_git_exec_dyn(info.base_repo, st_chk, NULL, 0, &main_st, NULL, err_buf, err_cap, 4096) != 0) {
        free(main_st);
        return -1;
    }
    bool main_dirty = (main_st && main_st[0] != '\0');
    free(main_st);
    if (main_dirty) {
        wt_set_err(err_buf, err_cap, "main repository has uncommitted tracked changes; commit or stash first");
        return -1;
    }

    /* Commit dirty worktree changes on its branch first */
    if (info.is_dirty) {
        char* add_argv[] = {(char*)"git", (char*)"add", (char*)"-A", NULL};
        if (wt_git_exec_buf(info.path, add_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
        char cmsg[256];
        snprintf(cmsg,
                 sizeof(cmsg),
                 "%s",
                 (commit_msg_or_null && commit_msg_or_null[0]) ? commit_msg_or_null
                                                               : "chore(worktree): save changes");
        char* cm_argv[] = {(char*)"git", (char*)"commit", (char*)"-m", cmsg, NULL};
        if (wt_git_exec_buf(info.path, cm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    }

    char mmsg[256];
    snprintf(mmsg,
             sizeof(mmsg),
             "%s",
             (commit_msg_or_null && commit_msg_or_null[0]) ? commit_msg_or_null
                                                           : "merge worktree changes");
    if (squash) {
        char* mg_argv[] = {(char*)"git", (char*)"merge", (char*)"--squash", info.branch, NULL};
        if (wt_git_exec_buf(info.base_repo, mg_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
        char* cm_argv[] = {(char*)"git", (char*)"commit", (char*)"-m", mmsg, NULL};
        if (wt_git_exec_buf(info.base_repo, cm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    } else {
        char* mg_argv[] = {(char*)"git", (char*)"merge", (char*)"--no-ff", (char*)"-m", mmsg, info.branch, NULL};
        if (wt_git_exec_buf(info.base_repo, mg_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    }

    if (delete_after) {
        (void)coding_worktree_remove(info.base_repo, info.path, true, true, NULL, 0);
    }
    return 0;
}

int
coding_worktree_remove(const char* repo_or_wt,
                       const char* name_or_path,
                       bool        force,
                       bool        delete_branch,
                       char*       err_buf,
                       size_t      err_cap)
{
    coding_worktree_info_t info;
    if (coding_worktree_resolve_target(repo_or_wt, name_or_path, &info, err_buf, err_cap) != 0) {
        return -1;
    }
    if (info.is_main) {
        wt_set_err(err_buf, err_cap, "refusing to remove main repository worktree");
        return -1;
    }
    if (force) {
        char* rm_argv[] = {(char*)"git", (char*)"worktree", (char*)"remove", (char*)"--force", info.path, NULL};
        if (wt_git_exec_buf(info.base_repo, rm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    } else {
        char* rm_argv[] = {(char*)"git", (char*)"worktree", (char*)"remove", info.path, NULL};
        if (wt_git_exec_buf(info.base_repo, rm_argv, NULL, 0, err_buf, err_cap) != 0) {
            return -1;
        }
    }
    if (delete_branch && info.branch[0]) {
        char* br_argv[] = {(char*)"git",
                           (char*)"branch",
                           force ? (char*)"-D" : (char*)"-d",
                           info.branch,
                           NULL};
        (void)wt_git_exec_buf(info.base_repo, br_argv, NULL, 0, NULL, 0);
    }
    return 0;
}

int
coding_worktree_clean(const char* repo_or_wt,
                      bool        include_dirty,
                      size_t*     out_removed,
                      char*       err_buf,
                      size_t      err_cap)
{
    if (out_removed) {
        *out_removed = 0;
    }
    coding_worktree_info_t items[64];
    size_t                 cnt = 0;
    if (coding_worktree_list(repo_or_wt, items, 64, &cnt, err_buf, err_cap) != 0) {
        return -1;
    }
    size_t removed = 0;
    char   main_repo[PATH_MAX] = {0};
    for (size_t i = 0; i < cnt; i++) {
        if (!main_repo[0] && items[i].base_repo[0]) {
            snprintf(main_repo, sizeof(main_repo), "%s", items[i].base_repo);
        }
        if (items[i].is_main || !items[i].is_managed) {
            continue;
        }
        if (items[i].is_dirty && !include_dirty) {
            continue;
        }
        if (coding_worktree_remove(items[i].base_repo, items[i].path, include_dirty, true, NULL, 0) == 0) {
            removed++;
        }
    }
    if (main_repo[0]) {
        char* p_argv[] = {(char*)"git", (char*)"worktree", (char*)"prune", NULL};
        (void)wt_git_exec_buf(main_repo, p_argv, NULL, 0, NULL, 0);
    }
    if (out_removed) {
        *out_removed = removed;
    }
    return 0;
}
