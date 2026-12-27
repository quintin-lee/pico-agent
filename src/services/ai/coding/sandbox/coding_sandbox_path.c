#include "services/ai/coding/sandbox/coding_sandbox_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox_path_special_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

bool
coding_path_is_within(const char* canonical_root, const char* candidate)
{
    if (!canonical_root || !canonical_root[0] || !candidate || !candidate[0]) {
        return false;
    }
    size_t rlen = strlen(canonical_root);
    if (rlen == 1 && canonical_root[0] == '/') {
        return candidate[0] == '/';
    }
    if (strncmp(candidate, canonical_root, rlen) != 0) {
        return false;
    }
    return candidate[rlen] == '\0' || candidate[rlen] == '/';
}

bool
coding_sandbox_resolve_git_dir_for_root(const char* root_real,
                         char*       out_gitdir,
                         size_t      gitdir_cap,
                         char*       out_commondir,
                         size_t      common_cap)
{
    if (out_gitdir && gitdir_cap > 0) {
        out_gitdir[0] = '\0';
    }
    if (out_commondir && common_cap > 0) {
        out_commondir[0] = '\0';
    }
    if (!root_real || !root_real[0] || !out_gitdir || gitdir_cap == 0) {
        return false;
    }

    char dotgit[PATH_MAX + 16];
    if (snprintf(dotgit, sizeof(dotgit), "%s/.git", root_real) >= (int)sizeof(dotgit)) {
        return false;
    }
    struct stat st;
    if (stat(dotgit, &st) != 0) {
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        if (strlen(dotgit) >= gitdir_cap) {
            return false;
        }
        snprintf(out_gitdir, gitdir_cap, "%s", dotgit);
        return true;
    }
    if (!S_ISREG(st.st_mode)) {
        return false;
    }

    FILE* fp = fopen(dotgit, "rb");
    if (!fp) {
        return false;
    }
    char line[PATH_MAX + 32];
    bool found = false;
    if (fgets(line, sizeof(line), fp) && strncmp(line, "gitdir:", 7) == 0) {
        char* p = line + 7;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r' || p[len - 1] == ' ' ||
                           p[len - 1] == '\t')) {
            p[--len] = '\0';
        }
        if (p[0]) {
            char joined[PATH_MAX];
            if (p[0] == '/') {
                snprintf(joined, sizeof(joined), "%s", p);
            } else {
                snprintf(joined, sizeof(joined), "%s/%s", root_real, p);
            }
            char real_gd[PATH_MAX];
            if (realpath(joined, real_gd)) {
                snprintf(out_gitdir, gitdir_cap, "%s", real_gd);
            } else {
                snprintf(out_gitdir, gitdir_cap, "%s", joined);
            }
            found = true;
        }
    }
    fclose(fp);

    if (found && out_commondir && common_cap > 0) {
        char cm_file[PATH_MAX + 32];
        if (snprintf(cm_file, sizeof(cm_file), "%s/commondir", out_gitdir) < (int)sizeof(cm_file)) {
            FILE* cfp = fopen(cm_file, "rb");
            if (cfp) {
                char cline[PATH_MAX];
                if (fgets(cline, sizeof(cline), cfp)) {
                    size_t clen = strlen(cline);
                    while (clen > 0 &&
                           (cline[clen - 1] == '\n' || cline[clen - 1] == '\r' ||
                            cline[clen - 1] == ' ' || cline[clen - 1] == '\t')) {
                        cline[--clen] = '\0';
                    }
                    if (cline[0]) {
                        char joined_c[PATH_MAX];
                        if (cline[0] == '/') {
                            snprintf(joined_c, sizeof(joined_c), "%s", cline);
                        } else {
                            snprintf(joined_c, sizeof(joined_c), "%s/%s", out_gitdir, cline);
                        }
                        char real_c[PATH_MAX];
                        if (realpath(joined_c, real_c)) {
                            snprintf(out_commondir, common_cap, "%s", real_c);
                        } else {
                            snprintf(out_commondir, common_cap, "%s", joined_c);
                        }
                    }
                }
                fclose(cfp);
            }
        }
    }
    return found;
}

static bool
is_protected_within_gitdir(const char* gitdir, const char* resolved)
{
    if (!gitdir || !gitdir[0] || !coding_path_is_within(gitdir, resolved)) {
        return false;
    }
    size_t      glen = strlen(gitdir);
    const char* rel = resolved + glen;
    if (rel[0] == '/') {
        rel++;
    }
    static const char* const k_sub[] = {"hooks", "config", "objects", "HEAD", "info", "modules", "worktrees"};
    for (size_t i = 0; i < sizeof(k_sub) / sizeof(k_sub[0]); i++) {
        size_t plen = strlen(k_sub[i]);
        if (strncmp(rel, k_sub[i], plen) == 0 && (rel[plen] == '\0' || rel[plen] == '/')) {
            return true;
        }
    }
    return false;
}

static bool
is_protected_agent_config_path(const char* canonical_root, const char* resolved)
{
    if (!coding_path_is_within(canonical_root, resolved)) {
        return false;
    }
    size_t      rlen = strlen(canonical_root);
    const char* rel = resolved + rlen;
    if (rel[0] == '/') {
        rel++;
    }
    static const char* const k_agent_dirs[] = {
        ".pico-agent",
        ".codex",
        ".agents",
    };
    for (size_t i = 0; i < sizeof(k_agent_dirs) / sizeof(k_agent_dirs[0]); i++) {
        size_t plen = strlen(k_agent_dirs[i]);
        if (strncmp(rel, k_agent_dirs[i], plen) == 0 &&
            (rel[plen] == '\0' || rel[plen] == '/')) {
            return true;
        }
    }
    return false;
}

static bool
is_protected_git_path(const char* canonical_root, const char* resolved)
{
    if (coding_path_is_within(canonical_root, resolved)) {
        size_t      rlen = strlen(canonical_root);
        const char* rel = resolved + rlen;
        if (rel[0] == '/') {
            rel++;
        }
        /* Protect .git worktree pointer file itself */
        if (strcmp(rel, ".git") == 0) {
            return true;
        }
        static const char* const k_protected[] = {
            ".git/hooks", ".git/config", ".git/objects", ".git/HEAD",
            ".git/info", ".git/modules", ".git/worktrees",
        };
        for (size_t i = 0; i < sizeof(k_protected) / sizeof(k_protected[0]); i++) {
            size_t plen = strlen(k_protected[i]);
            if (strncmp(rel, k_protected[i], plen) == 0 &&
                (rel[plen] == '\0' || rel[plen] == '/')) {
                return true;
            }
        }
    }
    /* Also protect resolved worktree gitdir and commondir metadata */
    char gitdir[PATH_MAX];
    char commondir[PATH_MAX];
    if (coding_sandbox_resolve_git_dir_for_root(
            canonical_root, gitdir, sizeof(gitdir), commondir, sizeof(commondir))) {
        if (is_protected_within_gitdir(gitdir, resolved) ||
            (commondir[0] && is_protected_within_gitdir(commondir, resolved))) {
            return true;
        }
    }
    return false;
}

size_t
coding_sandbox_canonicalize_extra_dirs(const char* const* extra_dirs,
                        size_t             extra_count,
                        char               out_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX])
{
    if (!extra_dirs || extra_count == 0) {
        return 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < extra_count && n < AI_MAX_EXTRA_WRITABLE_DIRS; i++) {
        if (!extra_dirs[i] || !extra_dirs[i][0]) {
            continue;
        }
        char resolved[PATH_MAX];
        if (realpath(extra_dirs[i], resolved) != NULL) {
            bool dup = false;
            for (size_t j = 0; j < n; j++) {
                if (strcmp(out_real[j], resolved) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                snprintf(out_real[n], PATH_MAX, "%s", resolved);
                n++;
            }
        }
    }
    return n;
}

static bool
has_dotdot_segment(const char* rel)
{
    if (!rel) {
        return false;
    }
    const char* p = rel;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        const char* start = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            return true;
        }
    }
    return false;
}

static void
set_err(char* buf, size_t cap, const char* msg)
{
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "error");
    }
}

int
coding_resolve_path_ex(const char*        workspace_root,
                       const char* const* extra_writable_dirs,
                       size_t             extra_writable_dir_count,
                       const char*        input_path,
                       bool               for_write,
                       bool               allow_outside_read,
                       bool               allow_protected_git_write,
                       char*              out_path,
                       size_t             out_cap,
                       char*              err_buf,
                       size_t             err_cap)
{
    if (!workspace_root || !workspace_root[0] || !out_path || out_cap < 2) {
        set_err(err_buf, err_cap, "workspace_root is not configured");
        return -1;
    }

    char root_real[PATH_MAX];
    if (!realpath(workspace_root, root_real)) {
        set_err(err_buf, err_cap, "workspace_root does not exist");
        return -1;
    }

    /* Special-directory expansion (JeikCode special_dirs port): a leading
     * `~`/`$TMPDIR`/`$HOME` prefix resolves like the sandboxed shell would. */
    char   expanded[PATH_MAX];
    const char* rel_input = (input_path && input_path[0]) ? input_path : ".";
    if (coding_expand_special_prefix(rel_input, expanded, sizeof(expanded))) {
        rel_input = expanded;
    }
    char        joined[PATH_MAX];
    if (rel_input[0] == '/') {
        if (snprintf(joined, sizeof(joined), "%s", rel_input) >= (int)sizeof(joined)) {
            set_err(err_buf, err_cap, "path too long");
            return -1;
        }
    } else {
        if (strcmp(root_real, "/") == 0) {
            if (snprintf(joined, sizeof(joined), "/%s", rel_input) >= (int)sizeof(joined)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        } else {
            if (snprintf(joined, sizeof(joined), "%s/%s", root_real, rel_input) >=
                (int)sizeof(joined)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        }
    }

    char resolved[PATH_MAX];
    if (realpath(joined, resolved) == NULL) {
        /* Target may not exist yet: canonicalize nearest existing ancestor. */
        if (has_dotdot_segment(rel_input)) {
            set_err(err_buf, err_cap, "path traversal ('..') denied for non-existent path");
            return -1;
        }
        char ancestor[PATH_MAX];
        char tail[PATH_MAX];
        snprintf(ancestor, sizeof(ancestor), "%s", joined);
        tail[0] = '\0';

        char ancestor_real[PATH_MAX];
        bool found = false;
        for (;;) {
            if (realpath(ancestor, ancestor_real) != NULL) {
                found = true;
                break;
            }
            char* slash = strrchr(ancestor, '/');
            if (!slash) {
                break;
            }
            const char* seg = slash + 1;
            if (seg[0] != '\0') {
                char next_tail[PATH_MAX];
                if (tail[0] != '\0') {
                    if (snprintf(next_tail, sizeof(next_tail), "%s/%s", seg, tail) >=
                        (int)sizeof(next_tail)) {
                        set_err(err_buf, err_cap, "path too long");
                        return -1;
                    }
                } else {
                    snprintf(next_tail, sizeof(next_tail), "%s", seg);
                }
                snprintf(tail, sizeof(tail), "%s", next_tail);
            }
            if (slash == ancestor) {
                slash[1] = '\0';
                if (realpath(ancestor, ancestor_real) != NULL) {
                    found = true;
                }
                break;
            }
            *slash = '\0';
        }
        if (!found) {
            set_err(err_buf, err_cap, "cannot resolve path ancestor");
            return -1;
        }
        if (tail[0] == '\0') {
            snprintf(resolved, sizeof(resolved), "%s", ancestor_real);
        } else if (strcmp(ancestor_real, "/") == 0) {
            if (snprintf(resolved, sizeof(resolved), "/%s", tail) >= (int)sizeof(resolved)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        } else {
            if (snprintf(resolved, sizeof(resolved), "%s/%s", ancestor_real, tail) >=
                (int)sizeof(resolved)) {
                set_err(err_buf, err_cap, "path too long");
                return -1;
            }
        }
    }

    char   extra_real[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t extra_n = coding_sandbox_canonicalize_extra_dirs(extra_writable_dirs, extra_writable_dir_count, extra_real);

    bool in_workspace = coding_path_is_within(root_real, resolved);
    bool in_extra = false;
    for (size_t i = 0; i < extra_n; i++) {
        if (coding_path_is_within(extra_real[i], resolved)) {
            in_extra = true;
            break;
        }
    }

    if (for_write) {
        if (!in_workspace && !in_extra) {
            set_err(err_buf, err_cap, "write path escapes workspace_root");
            return -1;
        }
        if (!allow_protected_git_write) {
            bool protected_git = is_protected_git_path(root_real, resolved);
            if (!protected_git) {
                for (size_t i = 0; i < extra_n; i++) {
                    if (is_protected_git_path(extra_real[i], resolved)) {
                        protected_git = true;
                        break;
                    }
                }
            }
            if (protected_git) {
                set_err(err_buf, err_cap, "write to protected .git metadata is blocked");
                return -1;
            }
            bool protected_agent = is_protected_agent_config_path(root_real, resolved);
            if (!protected_agent) {
                for (size_t i = 0; i < extra_n; i++) {
                    if (is_protected_agent_config_path(extra_real[i], resolved)) {
                        protected_agent = true;
                        break;
                    }
                }
            }
            if (protected_agent) {
                set_err(err_buf,
                        err_cap,
                        "write to protected agent config directory (.pico-agent/.codex/.agents) is blocked");
                return -1;
            }
        }
    } else if (!allow_outside_read && !in_workspace && !in_extra) {
        set_err(err_buf, err_cap, "read path escapes workspace_root");
        return -1;
    }

    if (strlen(resolved) >= out_cap) {
        set_err(err_buf, err_cap, "resolved path exceeds buffer capacity");
        return -1;
    }
    snprintf(out_path, out_cap, "%s", resolved);
    return 0;
}

int
coding_resolve_path(const char* workspace_root,
                    const char* input_path,
                    bool        for_write,
                    bool        allow_outside_read,
                    bool        allow_protected_git_write,
                    char*       out_path,
                    size_t      out_cap,
                    char*       err_buf,
                    size_t      err_cap)
{
    return coding_resolve_path_ex(workspace_root,
                                  NULL,
                                  0,
                                  input_path,
                                  for_write,
                                  allow_outside_read,
                                  allow_protected_git_write,
                                  out_path,
                                  out_cap,
                                  err_buf,
                                  err_cap);
}

bool
coding_resolve_git_dirs(const char* workspace_root,
                        char*       out_git_dir,
                        size_t      dir_cap,
                        char*       out_common_dir,
                        size_t      common_cap)
{
    if (!workspace_root || !workspace_root[0]) {
        if (out_git_dir && dir_cap > 0) {
            out_git_dir[0] = '\0';
        }
        if (out_common_dir && common_cap > 0) {
            out_common_dir[0] = '\0';
        }
        return false;
    }
    char root_real[PATH_MAX];
    const char* canon = realpath(workspace_root, root_real) ? root_real : workspace_root;
    return coding_sandbox_resolve_git_dir_for_root(canon, out_git_dir, dir_cap, out_common_dir, common_cap);
}

