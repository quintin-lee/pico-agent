#include "services/ai/coding/sandbox/coding_sandbox_priv.h"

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