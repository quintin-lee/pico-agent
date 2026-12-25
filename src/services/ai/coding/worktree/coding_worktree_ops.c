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

bool
coding_worktree_is_valid_name(const char* name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len > 63 || name[0] == '-' || name[0] == '.') {
        return false;
    }
    if (strstr(name, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }
    return true;
}

bool
wt_read_first_line(const char* path, char* out, size_t cap)
{
    if (!path || !out || cap == 0) {
        return false;
    }
    FILE* f = fopen(path, "r");
    if (!f) {
        return false;
    }
    bool ok = (fgets(out, (int)cap, f) != NULL);
    fclose(f);
    if (!ok) {
        out[0] = '\0';
        return false;
    }
    wt_trim_newline(out);
    return out[0] != '\0';
}

bool
coding_worktree_resolve_verified_main_repo(const char* ws_path, char* out_main_repo, size_t cap)
{
    if (!ws_path || !ws_path[0] || !out_main_repo || cap == 0) {
        return false;
    }
    out_main_repo[0] = '\0';

    char ws_real[PATH_MAX];
    if (!realpath(ws_path, ws_real)) {
        return false;
    }
    char dot_git[PATH_MAX + 8];
    if (snprintf(dot_git, sizeof(dot_git), "%s/.git", ws_real) >= (int)sizeof(dot_git)) {
        return false;
    }
    struct stat st;
    if (lstat(dot_git, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }

    char gitdir[PATH_MAX] = {0};
    char commondir[PATH_MAX] = {0};
    if (!coding_resolve_git_dirs(ws_real, gitdir, sizeof(gitdir), commondir, sizeof(commondir))) {
        return false;
    }
    if (!gitdir[0] || !commondir[0]) {
        return false;
    }

    /* gitdir must live under <commondir>/worktrees/ */
    char expected_prefix[PATH_MAX + 16];
    int  pn = snprintf(expected_prefix, sizeof(expected_prefix), "%s/worktrees/", commondir);
    if (pn < 0 || (size_t)pn >= sizeof(expected_prefix) ||
        strncmp(gitdir, expected_prefix, (size_t)pn) != 0) {
        return false;
    }

    /* Bidirectional check: <gitdir>/gitdir must point right back to ws_real/.git */
    char back_file[PATH_MAX + 16];
    if (snprintf(back_file, sizeof(back_file), "%s/gitdir", gitdir) >= (int)sizeof(back_file)) {
        return false;
    }
    char back_path[PATH_MAX] = {0};
    if (!wt_read_first_line(back_file, back_path, sizeof(back_path))) {
        return false;
    }
    char back_abs[PATH_MAX];
    if (back_path[0] == '/') {
        snprintf(back_abs, sizeof(back_abs), "%s", back_path);
    } else {
        if (snprintf(back_abs, sizeof(back_abs), "%s/%s", gitdir, back_path) >= (int)sizeof(back_abs)) {
            return false;
        }
    }
    char back_real[PATH_MAX];
    if (!realpath(back_abs, back_real)) {
        return false;
    }
    char* slash = strrchr(back_real, '/');
    if (!slash || strcmp(slash + 1, ".git") != 0) {
        return false;
    }
    if (slash == back_real) {
        back_real[1] = '\0';
    } else {
        *slash = '\0';
    }
    if (strcmp(back_real, ws_real) != 0) {
        return false;
    }

    /* Non-bare main repo root is parent directory of commondir (<main>/.git) */
    char main_cand[PATH_MAX];
    snprintf(main_cand, sizeof(main_cand), "%s", commondir);
    char* cslash = strrchr(main_cand, '/');
    if (!cslash || strcmp(cslash + 1, ".git") != 0) {
        return false;
    }
    if (cslash == main_cand) {
        main_cand[1] = '\0';
    } else {
        *cslash = '\0';
    }
    char main_real[PATH_MAX];
    if (!realpath(main_cand, main_real)) {
        return false;
    }
    char main_dot_git[PATH_MAX + 8];
    if (snprintf(main_dot_git, sizeof(main_dot_git), "%s/.git", main_real) >= (int)sizeof(main_dot_git)) {
        return false;
    }
    struct stat mst;
    if (stat(main_dot_git, &mst) != 0) {
        return false;
    }

    int wn = snprintf(out_main_repo, cap, "%s", main_real);
    return (wn > 0 && (size_t)wn < cap);
}

bool
coding_worktree_resolve_repo_root(const char* path, char* out_main_repo, size_t cap)
{
    if (!path || !path[0] || !out_main_repo || cap == 0) {
        return false;
    }
    out_main_repo[0] = '\0';
    char   top[PATH_MAX] = {0};
    char*  argv[] = {(char*)"git", (char*)"rev-parse", (char*)"--show-toplevel", NULL};
    if (wt_git_exec_buf(path, argv, top, sizeof(top), NULL, 0) != 0) {
        return false;
    }
    wt_trim_newline(top);
    if (!top[0]) {
        return false;
    }
    char top_real[PATH_MAX];
    if (!realpath(top, top_real)) {
        return false;
    }
    if (coding_worktree_resolve_verified_main_repo(top_real, out_main_repo, cap)) {
        return true;
    }
    int n = snprintf(out_main_repo, cap, "%s", top_real);
    return (n > 0 && (size_t)n < cap);
}

bool
wt_build_managed_dir(const char* main_repo, const char* name, char* out_dir, size_t cap)
{
    char pico_home[PATH_MAX];
    if (!wt_get_pico_home(pico_home, sizeof(pico_home))) {
        return false;
    }
    uint64_t h = wt_fnv1a64(main_repo);
    int      n = snprintf(out_dir,
                          cap,
                          "%s/worktrees/%012llx/%s",
                          pico_home,
                          (unsigned long long)(h & 0xffffffffffffULL),
                          name);
    return (n > 0 && (size_t)n < cap);
}

void
wt_inspect_status(const char* main_repo, coding_worktree_info_t* info)
{
    if (!info || !info->path[0]) {
        return;
    }
    char*  st_out = NULL;
    size_t st_len = 0;
    char*  st_argv[] = {(char*)"git", (char*)"status", (char*)"--porcelain", NULL};
    if (wt_git_exec_dyn(info->path, st_argv, NULL, 0, &st_out, &st_len, NULL, 0, 65536) == 0 && st_out) {
        int cnt = 0;
        for (const char* p = st_out; *p; p++) {
            if (*p == '\n') {
                cnt++;
            }
        }
        if (st_len > 0 && st_out[st_len - 1] != '\n') {
            cnt++;
        }
        info->dirty_count = cnt;
        info->is_dirty = (cnt > 0);
    }
    free(st_out);

    if (!info->is_main && main_repo && main_repo[0] && info->head_commit[0]) {
        char   ab[128] = {0};
        char*  ab_argv[] = {(char*)"git",
                            (char*)"rev-list",
                            (char*)"--left-right",
                            (char*)"--count",
                            (char*)"HEAD...HEAD",
                            NULL};
        char   spec[128];
        snprintf(spec, sizeof(spec), "HEAD...%.40s", info->head_commit);
        ab_argv[4] = spec;
        if (wt_git_exec_buf(main_repo, ab_argv, ab, sizeof(ab), NULL, 0) == 0) {
            int behind = 0, ahead = 0;
            if (sscanf(ab, "%d %d", &behind, &ahead) == 2) {
                info->behind_count = behind;
                info->ahead_count = ahead;
            }
        }
    }
}

int
coding_worktree_create(const char*             base_repo,
                       const char*             name_or_null,
                       const char*             base_ref_or_null,
                       coding_worktree_info_t* out_info,
                       char*                   err_buf,
                       size_t                  err_cap)
{
    char main_repo[PATH_MAX];
    if (!coding_worktree_resolve_repo_root(base_repo && base_repo[0] ? base_repo : ".", main_repo, sizeof(main_repo))) {
        wt_set_err(err_buf, err_cap, "not inside a git repository");
        return -1;
    }

    char name[128];
    if (name_or_null && name_or_null[0]) {
        if (!coding_worktree_is_valid_name(name_or_null)) {
            wt_set_err(err_buf, err_cap, "invalid worktree name (use 1..63 chars of [a-zA-Z0-9._-], no '..')");
            return -1;
        }
        snprintf(name, sizeof(name), "%s", name_or_null);
    } else {
        unsigned int r = (unsigned int)(time(NULL) ^ (getpid() << 16));
        snprintf(name, sizeof(name), "wt-%ld-%04x", (long)time(NULL), r & 0xffffU);
    }

    char wt_dir[PATH_MAX];
    if (!wt_build_managed_dir(main_repo, name, wt_dir, sizeof(wt_dir))) {
        wt_set_err(err_buf, err_cap, "failed to resolve managed worktree directory");
        return -1;
    }

    /* Ensure parent directory exists */
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", wt_dir);
    char* slash = strrchr(parent, '/');
    if (slash) {
        *slash = '\0';
        if (!wt_mkdir_p(parent, 0700)) {
            wt_set_err(err_buf, err_cap, "failed to create worktree parent directory");
            return -1;
        }
    }

    char branch[192];
    snprintf(branch, sizeof(branch), "pico/wt/%s", name);
    const char* base_ref = (base_ref_or_null && base_ref_or_null[0]) ? base_ref_or_null : "HEAD";

    struct stat st;
    if (stat(wt_dir, &st) == 0) {
        /* If directory already exists and is a verified worktree of this repo, reuse it */
        char existing_main[PATH_MAX];
        if (coding_worktree_resolve_verified_main_repo(wt_dir, existing_main, sizeof(existing_main)) &&
            strcmp(existing_main, main_repo) == 0) {
            if (out_info) {
                memset(out_info, 0, sizeof(*out_info));
                snprintf(out_info->name, sizeof(out_info->name), "%s", name);
                snprintf(out_info->branch, sizeof(out_info->branch), "%s", branch);
                snprintf(out_info->path, sizeof(out_info->path), "%s", wt_dir);
                snprintf(out_info->base_repo, sizeof(out_info->base_repo), "%s", main_repo);
                out_info->is_managed = true;
                char* rev_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"HEAD", NULL};
                (void)wt_git_exec_buf(wt_dir, rev_argv, out_info->head_commit, sizeof(out_info->head_commit), NULL, 0);
                wt_trim_newline(out_info->head_commit);
                wt_inspect_status(main_repo, out_info);
            }
            return 0;
        }
        wt_set_err(err_buf, err_cap, "worktree directory already exists and is not a valid worktree of this repo");
        return -1;
    }

    if (!base_ref || !base_ref[0] || base_ref[0] == '-' ||
        strpbrk(base_ref, " \t\r\n") != NULL) {
        wt_set_err(err_buf, err_cap, "invalid base_ref");
        return -1;
    }
    char* add_argv[] = {(char*)"git",
                        (char*)"worktree",
                        (char*)"add",
                        (char*)"-b",
                        branch,
                        wt_dir,
                        (char*)base_ref,
                        NULL};
    if (wt_git_exec_buf(main_repo, add_argv, NULL, 0, err_buf, err_cap) != 0) {
        return -1;
    }

    if (out_info) {
        memset(out_info, 0, sizeof(*out_info));
        snprintf(out_info->name, sizeof(out_info->name), "%s", name);
        snprintf(out_info->branch, sizeof(out_info->branch), "%s", branch);
        snprintf(out_info->path, sizeof(out_info->path), "%s", wt_dir);
        snprintf(out_info->base_repo, sizeof(out_info->base_repo), "%s", main_repo);
        out_info->is_managed = true;
        char* rev_argv[] = {(char*)"git", (char*)"rev-parse", (char*)"HEAD", NULL};
        (void)wt_git_exec_buf(wt_dir, rev_argv, out_info->head_commit, sizeof(out_info->head_commit), NULL, 0);
        wt_trim_newline(out_info->head_commit);
        wt_inspect_status(main_repo, out_info);
    }
    return 0;
}

int
coding_worktree_list(const char*             repo_or_wt,
                     coding_worktree_info_t* out_items,
                     size_t                  max_items,
                     size_t*                 out_count,
                     char*                   err_buf,
                     size_t                  err_cap)
{
    if (out_count) {
        *out_count = 0;
    }
    char main_repo[PATH_MAX];
    if (!coding_worktree_resolve_repo_root(repo_or_wt && repo_or_wt[0] ? repo_or_wt : ".", main_repo, sizeof(main_repo))) {
        wt_set_err(err_buf, err_cap, "not inside a git repository");
        return -1;
    }

    char*  raw = NULL;
    size_t rlen = 0;
    char*  argv[] = {(char*)"git", (char*)"worktree", (char*)"list", (char*)"--porcelain", NULL};
    if (wt_git_exec_dyn(main_repo, argv, NULL, 0, &raw, &rlen, err_buf, err_cap, 262144) != 0 || !raw) {
        free(raw);
        return -1;
    }

    size_t                 cnt = 0;
    coding_worktree_info_t cur;
    memset(&cur, 0, sizeof(cur));
    bool has_cur = false;

    char* saveptr = NULL;
    char* line = strtok_r(raw, "\n", &saveptr);
    for (;;) {
        if (!line || line[0] == '\0') {
            if (has_cur && out_items && cnt < max_items) {
                snprintf(cur.base_repo, sizeof(cur.base_repo), "%s", main_repo);
                cur.is_main = (strcmp(cur.path, main_repo) == 0);
                if (strncmp(cur.branch, "pico/wt/", 8) == 0) {
                    cur.is_managed = true;
                    snprintf(cur.name, sizeof(cur.name), "%.127s", cur.branch + 8);
                } else {
                    const char* base = strrchr(cur.path, '/');
                    snprintf(cur.name, sizeof(cur.name), "%.127s", base ? base + 1 : cur.path);
                }
                wt_inspect_status(main_repo, &cur);
                out_items[cnt++] = cur;
            }
            memset(&cur, 0, sizeof(cur));
            has_cur = false;
            if (!line) {
                break;
            }
        } else if (strncmp(line, "worktree ", 9) == 0) {
            /* Flush previous entry if porcelain omitted blank line */
            if (has_cur && out_items && cnt < max_items) {
                snprintf(cur.base_repo, sizeof(cur.base_repo), "%s", main_repo);
                cur.is_main = (strcmp(cur.path, main_repo) == 0);
                if (strncmp(cur.branch, "pico/wt/", 8) == 0) {
                    cur.is_managed = true;
                    snprintf(cur.name, sizeof(cur.name), "%.127s", cur.branch + 8);
                } else {
                    const char* base = strrchr(cur.path, '/');
                    snprintf(cur.name, sizeof(cur.name), "%.127s", base ? base + 1 : cur.path);
                }
                wt_inspect_status(main_repo, &cur);
                out_items[cnt++] = cur;
            }
            memset(&cur, 0, sizeof(cur));
            has_cur = true;
            char realp[PATH_MAX];
            if (realpath(line + 9, realp)) {
                snprintf(cur.path, sizeof(cur.path), "%s", realp);
            } else {
                snprintf(cur.path, sizeof(cur.path), "%s", line + 9);
            }
        } else if (strncmp(line, "HEAD ", 5) == 0) {
            snprintf(cur.head_commit, sizeof(cur.head_commit), "%.40s", line + 5);
        } else if (strncmp(line, "branch refs/heads/", 18) == 0) {
            snprintf(cur.branch, sizeof(cur.branch), "%s", line + 18);
        } else if (strcmp(line, "detached") == 0) {
            cur.is_detached = true;
        }
        line = strtok_r(NULL, "\n", &saveptr);
    }

    free(raw);
    if (out_count) {
        *out_count = cnt;
    }
    return 0;
}
