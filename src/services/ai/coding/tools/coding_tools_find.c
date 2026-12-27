#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/policy/path_gate_priv.h"
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Tool 6: find_files                                                         */
/* -------------------------------------------------------------------------- */

static bool
has_glob_meta(const char* s)
{
    return s && strpbrk(s, "*?[") != NULL;
}

static void
find_files_walk(const char*   root_real,
                const char*   dir_path,
                const char*   pattern,
                bool          is_glob,
                int           depth,
                int           max_results,
                int*          found,
                bool*         truncated,
                csilk_json_t* files)
{
    if (depth > 12 || *found >= max_results) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (should_skip_dir(ent->d_name) || strcmp(ent->d_name, ".cache") == 0 ||
            strcmp(ent->d_name, "dist") == 0) {
            continue;
        }
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name) >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            find_files_walk(
                root_real, full, pattern, is_glob, depth + 1, max_results, found, truncated, files);
            continue;
        }
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
            continue;
        }
        /* Sensitive-file exclusion (single source of truth with the rg glob list
         * and the search fallback walker). */
        if (pg_is_sensitive_path(full)) {
            continue;
        }
        const char* rel = make_relative_display(root_real, full);
        bool        match = false;
        if (!pattern || !pattern[0] || strcmp(pattern, "*") == 0) {
            match = true;
        } else if (is_glob) {
            match = (fnmatch(pattern, rel, FNM_CASEFOLD) == 0) ||
                    (fnmatch(pattern, ent->d_name, FNM_CASEFOLD) == 0);
        } else {
            match = (strcasestr(rel, pattern) != NULL);
        }
        if (match) {
            if (*found >= max_results) {
                *truncated = true;
                break;
            }
            csilk_json_array_append(files, csilk_json_string_new(rel));
            (*found)++;
        }
    }
    closedir(d);
}

typedef struct {
    char    rel[PATH_MAX];
    int64_t mtime_sec;
    int64_t mtime_nsec;
} find_entry_t;

static int
find_entry_mtime_cmp(const void* a, const void* b)
{
    const find_entry_t* ea = (const find_entry_t*)a;
    const find_entry_t* eb = (const find_entry_t*)b;
    if (ea->mtime_sec != eb->mtime_sec) {
        return (eb->mtime_sec > ea->mtime_sec) ? 1 : -1;
    }
    if (ea->mtime_nsec != eb->mtime_nsec) {
        return (eb->mtime_nsec > ea->mtime_nsec) ? 1 : -1;
    }
    return strcmp(ea->rel, eb->rel);
}

static void
collect_find_entry(find_entry_t** arr,
                   size_t*        count,
                   size_t*        cap,
                   const char*    abs_path,
                   const char*    rel_path)
{
    if (*count >= *cap) {
        size_t        ncap = (*cap == 0) ? 128 : (*cap * 2);
        find_entry_t* na = (find_entry_t*)realloc(*arr, ncap * sizeof(find_entry_t));
        if (!na) {
            return;
        }
        *arr = na;
        *cap = ncap;
    }
    find_entry_t* e = &(*arr)[(*count)++];
    snprintf(e->rel, sizeof(e->rel), "%s", rel_path);
    struct stat fst;
    if (stat(abs_path, &fst) == 0) {
        e->mtime_sec = (int64_t)fst.st_mtim.tv_sec;
        e->mtime_nsec = (int64_t)fst.st_mtim.tv_nsec;
    } else {
        e->mtime_sec = 0;
        e->mtime_nsec = 0;
    }
}

char*
coding_tool_exec_find_files(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* pattern = csilk_json_get_string(args, "pattern");
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* sort_by_raw = csilk_json_get_string(args, "sort_by");
    bool        sort_mtime = (sort_by_raw && strcasecmp(sort_by_raw, "mtime") == 0);
    const char* sort_by_label = sort_mtime ? "mtime" : "path";
    bool        include_hidden = csilk_json_as_bool(csilk_json_get(args, "include_hidden"), false);
    int         max_results = (int)db_get_int(args, "max_results");
    if (!pattern || !pattern[0]) {
        pattern = "*";
    }
    if (max_results <= 0) {
        max_results = 100;
    }
    if (max_results > 500) {
        max_results = 500;
    }
    int collect_cap = sort_mtime ? (max_results * 4) : max_results;
    if (collect_cap > 2000) {
        collect_cap = 2000;
    }

    char resolved[PATH_MAX];
    char err_buf[256] = {0};
    bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               (rel_path && rel_path[0]) ? rel_path : ".",
                               false,
                               allow_outside,
                               false,
                               resolved,
                               sizeof(resolved),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
    }

    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        const char* req = (rel_path && rel_path[0]) ? rel_path : ".";
        char* fmsg = ai_tool_feedback_path_not_found(
            ctx->workspace_root, req, "path is not a directory");
        if (fmsg) {
            char* fres = ai_tool_json_error(fmsg, 0);
            free(fmsg);
            return fres;
        }
        return ai_tool_json_error("path is not a directory", 0);
    }

    csilk_json_t* files = csilk_json_array();
    int           found = 0;
    bool          truncated = false;
    bool          is_glob = has_glob_meta(pattern);
    bool          used_rg = false;
    find_entry_t* mentries = NULL;
    size_t        mcount = 0;
    size_t        mcap = 0;

    int out_pipe[2] = {-1, -1};
    if (pipe2(out_pipe, O_CLOEXEC) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            close(out_pipe[0]);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) {
                    close(devnull);
                }
            }
            dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[1]);
            const char* argv[24];
            int         idx = 0;
            argv[idx++] = "rg";
            argv[idx++] = "--files";
            argv[idx++] = "--color";
            argv[idx++] = "never";
            if (include_hidden) {
                argv[idx++] = "--hidden";
            }
            argv[idx++] = "--glob";
            argv[idx++] = "!.git";
            argv[idx++] = "--glob";
            argv[idx++] = "!node_modules";
            if (is_glob && pattern && pattern[0] && strcmp(pattern, "*") != 0) {
                argv[idx++] = "--iglob";
                argv[idx++] = pattern;
            }
            argv[idx++] = "--";
            argv[idx++] = resolved;
            argv[idx] = NULL;
            execvp("rg", (char* const*)argv);
            _exit(127);
        }
        close(out_pipe[1]);
        if (pid > 0) {
            FILE* fp = fdopen(out_pipe[0], "r");
            if (fp) {
                char*   line = NULL;
                size_t  cap = 0;
                ssize_t len = 0;
                while ((len = getline(&line, &cap, fp)) >= 0) {
                    if (len > 0 && line[len - 1] == '\n') {
                        line[len - 1] = '\0';
                    }
                    if (!line[0]) {
                        continue;
                    }
                    const char* rel = make_relative_display(ctx->workspace_root, line);
                    /* Sensitive-file post-filter: rg's globs are last-match-wins,
                     * so a user glob or .gitignore `!` can re-open a credential
                     * path; drop those here instead (single source of truth). */
                    {
                        const char* b = strrchr(rel, '/');
                        b = b ? b + 1 : rel;
                        if (pg_is_sensitive_basename(b)) {
                            continue;
                        }
                    }
                    bool        match = true;
                    if (!is_glob && pattern && pattern[0] && strcmp(pattern, "*") != 0) {
                        match = (strcasestr(rel, pattern) != NULL);
                    }
                    if (match) {
                        if (found >= collect_cap) {
                            truncated = true;
                            break;
                        }
                        if (sort_mtime) {
                            collect_find_entry(&mentries, &mcount, &mcap, line, rel);
                        } else {
                            csilk_json_array_append(files, csilk_json_string_new(rel));
                        }
                        found++;
                    }
                }
                free(line);
                fclose(fp);
            } else {
                close(out_pipe[0]);
            }
            if (truncated) {
                (void)kill(pid, SIGTERM);
            }
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            if (truncated ||
                (WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 1)) ||
                (WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE)) {
                used_rg = true;
            }
        } else {
            close(out_pipe[0]);
        }
    }

    if (!used_rg) {
        free(mentries);
        mentries = NULL;
        mcount = 0;
        mcap = 0;
        csilk_json_free(files);
        files = csilk_json_array();
        found = 0;
        truncated = false;
        find_files_walk(ctx->workspace_root,
                        resolved,
                        pattern,
                        is_glob,
                        1,
                        max_results,
                        &found,
                        &truncated,
                        files);
    } else if (sort_mtime && mcount > 0) {
        qsort(mentries, mcount, sizeof(find_entry_t), find_entry_mtime_cmp);
        size_t emit = mcount < (size_t)max_results ? mcount : (size_t)max_results;
        if (mcount > (size_t)max_results) {
            truncated = true;
        }
        for (size_t i = 0; i < emit; i++) {
            csilk_json_array_append(files, csilk_json_string_new(mentries[i].rel));
        }
    }
    free(mentries);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "pattern", pattern);
    csilk_json_add_string(res, "sort_by", sort_by_label);
    csilk_json_add_array(res, "files", files);
    csilk_json_add_bool(res, "truncated", truncated);
    csilk_json_add_bool(res, "gitignore_aware", used_rg);
    return ai_tool_json_serialize_free(res);
}
