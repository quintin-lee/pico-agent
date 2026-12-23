#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char name[128];
    char branch[192];
    char path[PATH_MAX];
    char head_commit[48];
    char base_repo[PATH_MAX];
    bool is_main;
    bool is_managed;
    bool is_detached;
    bool is_dirty;
    int  dirty_count;
    int  ahead_count;
    int  behind_count;
} coding_worktree_info_t;

/**
 * @brief Validate a worktree name (1..63 chars, [a-zA-Z0-9._-], no '..', no leading '-' or '.').
 */
bool coding_worktree_is_valid_name(const char* name);

/**
 * @brief Bidirectional verification that ws_path is a genuine linked git worktree
 *        registered inside its main repo's <commondir>/worktrees/.
 *        Prevents an untrusted directory from forging a .git pointer file to steal trust.
 * @return true and writes canonical main repo root into out_main_repo on success.
 */
bool coding_worktree_resolve_verified_main_repo(const char* ws_path,
                                                char*       out_main_repo,
                                                size_t      cap);

/**
 * @brief Resolve the canonical main repo root for any path inside a main repo,
 *        subdirectory, or linked git worktree.
 */
bool coding_worktree_resolve_repo_root(const char* path, char* out_main_repo, size_t cap);

/**
 * @brief Create a managed persistent worktree under <pico_home>/worktrees/<repo_hash12>/<name>
 *        on branch pico/wt/<name>.
 */
int coding_worktree_create(const char*             base_repo,
                           const char*             name_or_null,
                           const char*             base_ref_or_null,
                           coding_worktree_info_t* out_info,
                           char*                   err_buf,
                           size_t                  err_cap);

/**
 * @brief List all worktrees associated with repo_or_wt (main + linked + managed).
 */
int coding_worktree_list(const char*             repo_or_wt,
                         coding_worktree_info_t* out_items,
                         size_t                  max_items,
                         size_t*                 out_count,
                         char*                   err_buf,
                         size_t                  err_cap);

/**
 * @brief Resolve a worktree target by managed name, branch suffix, or filesystem path.
 */
int coding_worktree_resolve_target(const char*             repo_or_wt,
                                   const char*             name_or_path,
                                   coding_worktree_info_t* out_info,
                                   char*                   err_buf,
                                   size_t                  err_cap);

/**
 * @brief Compute git diff and stat between the worktree HEAD/working tree and main repo HEAD
 *        (or merge-base when committed changes exist). Caller frees *out_diff and *out_stat.
 */
int coding_worktree_diff(const char* repo_or_wt,
                         const char* name_or_path,
                         char**      out_diff,
                         char**      out_stat,
                         char*       err_buf,
                         size_t      err_cap);

/**
 * @brief Apply changes (committed + uncommitted tracked) from a worktree onto the main repo
 *        working tree via `git apply`. Checks with `--check` first.
 */
int coding_worktree_apply(const char* repo_or_wt,
                          const char* name_or_path,
                          bool        dry_run,
                          char*       err_buf,
                          size_t      err_cap);

/**
 * @brief Merge a worktree's branch back into the main repo's current branch.
 *        Commits uncommitted changes on the worktree branch first if present.
 *        Refuses if the main repo has dirty tracked files.
 */
int coding_worktree_merge(const char* repo_or_wt,
                          const char* name_or_path,
                          bool        squash,
                          const char* commit_msg_or_null,
                          bool        delete_after,
                          char*       err_buf,
                          size_t      err_cap);

/**
 * @brief Remove a linked worktree (refuses main worktree) and optionally delete its branch.
 */
int coding_worktree_remove(const char* repo_or_wt,
                           const char* name_or_path,
                           bool        force,
                           bool        delete_branch,
                           char*       err_buf,
                           size_t      err_cap);

/**
 * @brief Clean up managed pico/wt/<name> worktrees (only clean ones unless include_dirty=true)
 *        and run `git worktree prune`.
 */
int coding_worktree_clean(const char* repo_or_wt,
                          bool        include_dirty,
                          size_t*     out_removed,
                          char*       err_buf,
                          size_t      err_cap);

#ifdef __cplusplus
}
#endif
