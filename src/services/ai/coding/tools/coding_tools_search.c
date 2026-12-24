#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_outline.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/schema.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SEARCH_DEFAULT_MAX_RESULTS 50
#define SEARCH_SPILL_MAX_BYTES (512 * 1024)

/* -------------------------------------------------------------------------- */
/* Tool 3: search_files                                                       */
/* -------------------------------------------------------------------------- */

static bool
line_matches_search(const char* line, const char* pattern, bool case_insensitive)
{
    if (case_insensitive) {
        return strcasestr(line, pattern) != NULL;
    }
    return strstr(line, pattern) != NULL;
}

enum {
    SEARCH_MODE_CONTENT = 0,
    SEARCH_MODE_FILES = 1,
    SEARCH_MODE_COUNT = 2,
};

static void
search_fallback_walk(const char*   root_real,
                     const char*   dir_path,
                     const char*   pattern,
                     bool          case_insensitive,
                     int           search_mode,
                     int           depth,
                     int           max_results,
                     int*          found,
                     int*          total_matches,
                     bool*         truncated,
                     csilk_json_t* matches)
{
    if (depth > 8 || *found >= max_results) {
        return;
    }
    DIR* d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (should_skip_dir(ent->d_name)) {
            continue;
        }
        if (*found >= max_results) {
            *truncated = true;
            break;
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
            search_fallback_walk(root_real,
                                 full,
                                 pattern,
                                 case_insensitive,
                                 search_mode,
                                 depth + 1,
                                 max_results,
                                 found,
                                 total_matches,
                                 truncated,
                                 matches);
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_size > 2 * 1024 * 1024) {
            continue;
        }
        FILE* fp = fopen(full, "rb");
        if (!fp) {
            continue;
        }
        char*   line = NULL;
        size_t  cap = 0;
        ssize_t len = 0;
        int     line_no = 0;
        int     file_hits = 0;
        bool    is_bin = false;
        while ((len = getline(&line, &cap, fp)) >= 0) {
            line_no++;
            if (memchr(line, '\0', (size_t)len) != NULL) {
                is_bin = true;
                break; /* skip binary */
            }
            if (line_matches_search(line, pattern, case_insensitive)) {
                if (search_mode == SEARCH_MODE_COUNT) {
                    file_hits++;
                    continue;
                }
                if (*found >= max_results) {
                    *truncated = true;
                    break;
                }
                if (len > 0 && line[len - 1] == '\n') {
                    line[len - 1] = '\0';
                }
                if (strlen(line) > 300) {
                    line[300] = '\0';
                }
                csilk_json_t* m = csilk_json_object();
                csilk_json_add_string(m, "file", make_relative_display(root_real, full));
                csilk_json_add_number(
                    m, "line", search_mode == SEARCH_MODE_FILES ? 0.0 : (double)line_no);
                csilk_json_add_string(m, "text", search_mode == SEARCH_MODE_FILES ? "" : line);
                csilk_json_array_append(matches, m);
                (*found)++;
                if (total_matches) {
                    (*total_matches)++;
                }
                if (search_mode == SEARCH_MODE_FILES) {
                    break;
                }
            }
        }
        if (!is_bin && search_mode == SEARCH_MODE_COUNT && file_hits > 0) {
            if (*found >= max_results) {
                *truncated = true;
            } else {
                csilk_json_t* m = csilk_json_object();
                csilk_json_add_string(m, "file", make_relative_display(root_real, full));
                csilk_json_add_number(m, "count", (double)file_hits);
                csilk_json_array_append(matches, m);
                (*found)++;
                if (total_matches) {
                    *total_matches += file_hits;
                }
            }
        }
        free(line);
        fclose(fp);
    }
    closedir(d);
}

static bool
parse_rg_line(char* line, char** out_file, int* out_line, const char** out_text)
{
    if (!line || !line[0] || strcmp(line, "--") == 0) {
        return false;
    }
    char* p = line;
    while (*p) {
        if ((*p == ':' || *p == '-') && isdigit((unsigned char)p[1])) {
            char* num_start = p + 1;
            char* num_end = num_start;
            while (isdigit((unsigned char)*num_end)) {
                num_end++;
            }
            if (*num_end == *p) {
                *p = '\0';
                *num_end = '\0';
                int ln = atoi(num_start);
                if (ln > 0) {
                    *out_file = line;
                    *out_line = ln;
                    *out_text = num_end + 1;
                    return true;
                }
                *p = ':';
                *num_end = ':';
            }
        }
        p++;
    }
    return false;
}

static void
spill_write_all(int fd, const char* data, size_t len)
{
    size_t off = 0;
    while (fd >= 0 && off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        off += (size_t)w;
    }
}

static bool
parse_rg_count_line(char* line, char** out_file, int* out_count)
{
    if (!line || !line[0]) {
        return false;
    }
    char* colon = strrchr(line, ':');
    if (!colon || colon == line || !isdigit((unsigned char)colon[1])) {
        return false;
    }
    char* end = NULL;
    long  v = strtol(colon + 1, &end, 10);
    if (!end || *end != '\0' || v < 0) {
        return false;
    }
    *colon = '\0';
    *out_file = line;
    *out_count = (int)v;
    return true;
}

char*
coding_tool_exec_search_files(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* pattern = csilk_json_get_string(args, "pattern");
    const char* rel_path = csilk_json_get_string(args, "path");
    const char* glob = csilk_json_get_string(args, "glob");
    bool        case_insensitive = csilk_json_as_bool(csilk_json_get(args, "case_insensitive"), false);
    bool        literal = csilk_json_as_bool(csilk_json_get(args, "literal"), false);
    bool        files_only = csilk_json_as_bool(csilk_json_get(args, "files_only"), false);
    bool        multiline = csilk_json_as_bool(csilk_json_get(args, "multiline"), false);
    const char* output_mode_raw = csilk_json_get_string(args, "output_mode");
    int         search_mode = SEARCH_MODE_CONTENT;
    const char* output_mode_label = "content";
    if (output_mode_raw && output_mode_raw[0]) {
        if (strcasecmp(output_mode_raw, "files_with_matches") == 0 ||
            strcasecmp(output_mode_raw, "files") == 0) {
            search_mode = SEARCH_MODE_FILES;
            output_mode_label = "files_with_matches";
        } else if (strcasecmp(output_mode_raw, "count") == 0) {
            search_mode = SEARCH_MODE_COUNT;
            output_mode_label = "count";
        }
    } else if (files_only) {
        search_mode = SEARCH_MODE_FILES;
        output_mode_label = "files_with_matches";
    }
    int         context_lines = (int)db_get_int(args, "context_lines");
    int         max_results = (int)db_get_int(args, "max_results");
    int         offset = (int)db_get_int(args, "offset");
    const char* sort_by_raw = csilk_json_get_string(args, "sort_by");
    bool        sort_mtime = (sort_by_raw && strcasecmp(sort_by_raw, "mtime") == 0);
    const char* sort_by_label = sort_mtime ? "mtime" : "path";
    if (!pattern || !pattern[0]) {
        return ai_tool_json_error("pattern is required", 0);
    }
    if (offset < 0) {
        offset = 0;
    }
    if (context_lines < 0) {
        context_lines = 0;
    }
    if (context_lines > 5) {
        context_lines = 5;
    }
    if (max_results <= 0) {
        max_results = SEARCH_DEFAULT_MAX_RESULTS;
    }
    if (max_results > 200) {
        max_results = 200;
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

    csilk_json_t* matches = csilk_json_array();
    bool          truncated = false;
    bool          used_rg = false;
    int           total_matches = 0;
    char          spill_path[256] = {0};

    int out_pipe[2] = {-1, -1};
    if (pipe(out_pipe) == 0) {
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

            char        ctx_arg[16];
            snprintf(ctx_arg, sizeof(ctx_arg), "%d", context_lines);
            const char* argv[36];
            int         idx = 0;
            argv[idx++] = "rg";
            argv[idx++] = "--no-heading";
            argv[idx++] = "--color";
            argv[idx++] = "never";
            if (sort_mtime) {
                argv[idx++] = "--sortr";
                argv[idx++] = "modified";
            }
            if (multiline) {
                argv[idx++] = "-U";
                argv[idx++] = "--multiline-dotall";
            }
            if (search_mode == SEARCH_MODE_FILES) {
                argv[idx++] = "--files-with-matches";
            } else if (search_mode == SEARCH_MODE_COUNT) {
                argv[idx++] = "--count";
            } else {
                argv[idx++] = "--with-filename";
                argv[idx++] = "--line-number";
                if (context_lines > 0) {
                    argv[idx++] = "-C";
                    argv[idx++] = ctx_arg;
                }
            }
            if (case_insensitive) {
                argv[idx++] = "-i";
            }
            if (literal) {
                argv[idx++] = "-F";
            }
            argv[idx++] = "--glob";
            argv[idx++] = "!.git";
            argv[idx++] = "--glob";
            argv[idx++] = "!node_modules";
            if (glob && glob[0]) {
                argv[idx++] = "--glob";
                argv[idx++] = glob;
            }
            argv[idx++] = "--";
            argv[idx++] = pattern;
            argv[idx++] = resolved;
            argv[idx] = NULL;
            execvp("rg", (char* const*)argv);
            _exit(127);
        }
        close(out_pipe[1]);
        if (pid > 0) {
            tbuf_t spill_preview = {0};
            int    spill_fd = -1;
            size_t spill_bytes = 0;
            bool   killed_rg = false;

            FILE* fp = fdopen(out_pipe[0], "r");
            if (fp) {
                char*   line = NULL;
                size_t  cap = 0;
                ssize_t len = 0;
                int     found = 0;
                int     skipped = 0;
                tbuf_t  spill_line = {0};
                while ((len = getline(&line, &cap, fp)) >= 0) {
                    if (len > 0 && line[len - 1] == '\n') {
                        line[len - 1] = '\0';
                        len--;
                    }
                    if (!line[0]) {
                        continue;
                    }
                    if (truncated) {
                        if (spill_fd >= 0 && spill_bytes < SEARCH_SPILL_MAX_BYTES) {
                            size_t wlen = (size_t)len;
                            if (wlen > SEARCH_SPILL_MAX_BYTES - spill_bytes) {
                                wlen = SEARCH_SPILL_MAX_BYTES - spill_bytes;
                            }
                            spill_write_all(spill_fd, line, wlen);
                            spill_write_all(spill_fd, "\n", 1);
                            spill_bytes += wlen + 1;
                        }
                        if (spill_bytes >= SEARCH_SPILL_MAX_BYTES) {
                            kill(pid, SIGTERM);
                            killed_rg = true;
                            break;
                        }
                        continue;
                    }
                    spill_line.len = 0;
                    if (search_mode == SEARCH_MODE_FILES) {
                        if (skipped < offset) {
                            skipped++;
                            continue;
                        }
                        const char* rel = make_relative_display(ctx->workspace_root, line);
                        if (found >= max_results) {
                            tb_append(&spill_line, rel);
                            tb_append_n(&spill_line, "\n", 1);
                            truncated = true;
                        } else {
                            csilk_json_t* m = csilk_json_object();
                            csilk_json_add_string(m, "file", rel);
                            csilk_json_add_number(m, "line", 0.0);
                            csilk_json_add_string(m, "text", "");
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES) {
                                tb_append(&spill_preview, rel);
                                tb_append_n(&spill_preview, "\n", 1);
                            }
                            found++;
                            continue;
                        }
                    } else if (search_mode == SEARCH_MODE_COUNT) {
                        char* fpath = NULL;
                        int   cnt = 0;
                        if (!parse_rg_count_line(line, &fpath, &cnt)) {
                            continue;
                        }
                        total_matches += cnt;
                        if (skipped < offset) {
                            skipped++;
                            continue;
                        }
                        const char* rel = make_relative_display(ctx->workspace_root, fpath);
                        char        sbuf[PATH_MAX + 32];
                        int         sn = snprintf(sbuf, sizeof(sbuf), "%s:%d\n", rel, cnt);
                        if (found >= max_results) {
                            if (sn > 0) {
                                tb_append_n(&spill_line, sbuf, (size_t)sn);
                            }
                            truncated = true;
                        } else {
                            csilk_json_t* m = csilk_json_object();
                            csilk_json_add_string(m, "file", rel);
                            csilk_json_add_number(m, "count", (double)cnt);
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES && sn > 0) {
                                tb_append_n(&spill_preview, sbuf, (size_t)sn);
                            }
                            found++;
                            continue;
                        }
                    } else {
                        char*       fpath = NULL;
                        int         ln = 0;
                        const char* txt = NULL;
                        if (!parse_rg_line(line, &fpath, &ln, &txt)) {
                            continue;
                        }
                        if (skipped < offset) {
                            skipped++;
                            continue;
                        }
                        const char* rel = make_relative_display(ctx->workspace_root, fpath);
                        char        hdr[PATH_MAX + 32];
                        int         hn = snprintf(hdr, sizeof(hdr), "%s:%d:", rel, ln);
                        if (found >= max_results) {
                            if (hn > 0) {
                                tb_append_n(&spill_line, hdr, (size_t)hn);
                            }
                            tb_append(&spill_line, txt);
                            tb_append_n(&spill_line, "\n", 1);
                            truncated = true;
                        } else {
                            char txt_buf[304];
                            snprintf(txt_buf, sizeof(txt_buf), "%s", txt);
                            csilk_json_t* m = csilk_json_object();
                            csilk_json_add_string(m, "file", rel);
                            csilk_json_add_number(m, "line", (double)ln);
                            csilk_json_add_string(m, "text", txt_buf);
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES) {
                                if (hn > 0) {
                                    tb_append_n(&spill_preview, hdr, (size_t)hn);
                                }
                                tb_append(&spill_preview, txt);
                                tb_append_n(&spill_preview, "\n", 1);
                            }
                            found++;
                            continue;
                        }
                    }
                    if (truncated && spill_fd < 0) {
                        snprintf(spill_path, sizeof(spill_path), "/tmp/pico-agent-search-XXXXXX");
                        spill_fd = mkstemp(spill_path);
                        if (spill_fd >= 0) {
                            if (spill_preview.data && spill_preview.len > 0) {
                                spill_write_all(spill_fd, spill_preview.data, spill_preview.len);
                                spill_bytes += spill_preview.len;
                            }
                            if (spill_bytes < SEARCH_SPILL_MAX_BYTES && spill_line.data &&
                                spill_line.len > 0) {
                                spill_write_all(spill_fd, spill_line.data, spill_line.len);
                                spill_bytes += spill_line.len;
                            }
                        } else {
                            spill_path[0] = '\0';
                        }
                    }
                }
                free(spill_line.data);
                free(line);
                fclose(fp);
            } else {
                close(out_pipe[0]);
            }
            if (spill_fd >= 0) {
                close(spill_fd);
            }
            free(spill_preview.data);

            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            if (killed_rg ||
                (WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 1))) {
                used_rg = true;
            }
        } else {
            close(out_pipe[0]);
        }
    }

    if (!used_rg) {
        if (spill_path[0]) {
            unlink(spill_path);
            spill_path[0] = '\0';
        }
        csilk_json_free(matches);
        matches = csilk_json_array();
        total_matches = 0;
        int found = 0;
        search_fallback_walk(ctx->workspace_root,
                             resolved,
                             pattern,
                             case_insensitive,
                             search_mode,
                             1,
                             max_results,
                             &found,
                             &total_matches,
                             &truncated,
                             matches);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "pattern", pattern);
    csilk_json_add_string(res, "output_mode", output_mode_label);
    csilk_json_add_string(res, "sort_by", sort_by_label);
    if (search_mode == SEARCH_MODE_COUNT) {
        csilk_json_add_number(res, "total_matches", (double)total_matches);
    }
    csilk_json_add_array(res, "matches", matches);
    csilk_json_add_bool(res, "truncated", truncated);
    if (truncated && spill_path[0]) {
        csilk_json_add_string(res, "spill_path", spill_path);
        csilk_json_add_string(
            res,
            "hint",
            "Full matches saved to spill_path; inspect with read_file or narrow search_files.");
    }
    return ai_tool_json_serialize_free(res);
}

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
    if (pipe(out_pipe) == 0) {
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
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            if (WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 1)) {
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

