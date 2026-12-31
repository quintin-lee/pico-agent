#include "services/ai/coding/tools/coding_tools_search_priv.h"
#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/policy/path_gate_priv.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#define SEARCH_DEFAULT_MAX_RESULTS 50
#define SEARCH_SPILL_MAX_BYTES (512 * 1024)
#define SEARCH_MAX_PATHS 20

/* -------------------------------------------------------------------------- */
/* Tool 3: search_files                                                       */
/* -------------------------------------------------------------------------- */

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

    /* Collect search targets: `paths` (array, 1..20) takes precedence over `path`
     * (single dir/file). Heap-allocate resolved buffers to avoid an 80 KB stack frame. */
    const csilk_json_t* paths_arr = csilk_json_get_array(args, "paths");
    char                (*resolved_targets)[PATH_MAX] =
        (char (*)[PATH_MAX])calloc(SEARCH_MAX_PATHS, PATH_MAX);
    if (!resolved_targets) {
        return ai_tool_json_error("out of memory", 0);
    }
    const char* targets[SEARCH_MAX_PATHS];
    size_t      target_count = 0;
    bool        allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
    char        err_buf[256] = {0};
    if (paths_arr && csilk_json_is_array(paths_arr)) {
        size_t n = csilk_json_array_size(paths_arr);
        for (size_t i = 0; i < n && target_count < SEARCH_MAX_PATHS; i++) {
            const csilk_json_t* it = csilk_json_array_get(paths_arr, i);
            const char*         p = it ? csilk_json_string_value(it) : NULL;
            if (!p || !p[0]) {
                continue;
            }
            if (coding_resolve_path_ex(ctx->workspace_root,
                                       (const char* const*)ctx->extra_writable_dirs,
                                       ctx->extra_writable_dir_count,
                                       p,
                                       false,
                                       allow_outside,
                                       false,
                                       resolved_targets[target_count],
                                       sizeof(resolved_targets[target_count]),
                                       err_buf,
                                       sizeof(err_buf)) != 0) {
                free(resolved_targets);
                return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
            }
            targets[target_count] = resolved_targets[target_count];
            target_count++;
        }
    }
    if (target_count == 0) {
        const char* single = (rel_path && rel_path[0]) ? rel_path : ".";
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   single,
                                   false,
                                   allow_outside,
                                   false,
                                   resolved_targets[0],
                                   sizeof(resolved_targets[0]),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            free(resolved_targets);
            return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
        }
        targets[0] = resolved_targets[0];
        target_count = 1;
    }

    csilk_json_t* matches = csilk_json_array();
    bool          truncated = false;
    bool          used_rg = false;
    int           total_matches = 0;
    char          spill_path[256] = {0};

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

            char        ctx_arg[16];
            snprintf(ctx_arg, sizeof(ctx_arg), "%d", context_lines);
            /* Max fixed/optional flags = 22 + 20 targets + 1 NULL = 43. */
            const char* argv[48];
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
            for (size_t ti = 0; ti < target_count && idx < (int)(sizeof(argv) / sizeof(argv[0])) - 1; ti++) {
                argv[idx++] = targets[ti];
            }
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
                            coding_search_spill_write_all(spill_fd, line, wlen);
                            coding_search_spill_write_all(spill_fd, "\n", 1);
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
                    /* Sensitive-file post-filter: rg's globs are last-match-wins,
                     * so a user glob or .gitignore `!` can re-open a credential
                     * path; drop those here instead (single source of truth). */
                    {
                        const char* hit = line;
                        char        sep = 0;
                        char*       sep_pos = NULL;
                        if (search_mode != SEARCH_MODE_FILES) {
                            /* content/count lines are "<path>:<line>:<text>"; split at
                             * the first colon/dash followed by a digit. */
                            char* c = line;
                            while (*c) {
                                if ((*c == ':' || *c == '-') && isdigit((unsigned char)c[1])) {
                                    sep = *c;
                                    sep_pos = c;
                                    *c = '\0';
                                    break;
                                }
                                c++;
                            }
                        }
                        hit = line;
                        const char* b = strrchr(hit, '/');
                        b = b ? b + 1 : hit;
                        bool sensitive = pg_is_sensitive_basename(b);
                        if (sep_pos) {
                            *sep_pos = sep; /* restore before any downstream parse */
                        }
                        if (sensitive) {
                            continue;
                        }
                    }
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
                        if (!coding_search_parse_rg_count_line(line, &fpath, &cnt)) {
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
                        size_t      sn_len = (sn <= 0) ? 0
                                             : ((size_t)sn >= sizeof(sbuf) ? sizeof(sbuf) - 1 : (size_t)sn);
                        if (found >= max_results) {
                            if (sn_len > 0) {
                                tb_append_n(&spill_line, sbuf, sn_len);
                            }
                            truncated = true;
                        } else {
                            csilk_json_t* m = csilk_json_object();
                            csilk_json_add_string(m, "file", rel);
                            csilk_json_add_number(m, "count", (double)cnt);
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES && sn_len > 0) {
                                tb_append_n(&spill_preview, sbuf, sn_len);
                            }
                            found++;
                            continue;
                        }
                    } else {
                        char*       fpath = NULL;
                        int         ln = 0;
                        const char* txt = NULL;
                        bool        is_match = false;
                        if (!coding_search_parse_rg_line(line, context_lines > 0, &fpath, &ln, &txt, &is_match)) {
                            continue;
                        }
                        if (skipped < offset) {
                            skipped++;
                            continue;
                        }
                        const char* rel = make_relative_display(ctx->workspace_root, fpath);
                        char        hdr[PATH_MAX + 32];
                        int         hn = snprintf(hdr, sizeof(hdr), "%s:%d:", rel, ln);
                        size_t      hn_len = (hn <= 0) ? 0
                                             : ((size_t)hn >= sizeof(hdr) ? sizeof(hdr) - 1 : (size_t)hn);
                        if (found >= max_results) {
                            if (hn_len > 0) {
                                tb_append_n(&spill_line, hdr, hn_len);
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
                            if (!is_match) {
                                csilk_json_add_bool(m, "context", true);
                            }
                            csilk_json_array_append(matches, m);
                            if (spill_preview.len < SEARCH_SPILL_MAX_BYTES) {
                                if (hn_len > 0) {
                                    tb_append_n(&spill_preview, hdr, hn_len);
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
                                coding_search_spill_write_all(spill_fd, spill_preview.data, spill_preview.len);
                                spill_bytes += spill_preview.len;
                            }
                            if (spill_bytes < SEARCH_SPILL_MAX_BYTES && spill_line.data &&
                                spill_line.len > 0) {
                                coding_search_spill_write_all(spill_fd, spill_line.data, spill_line.len);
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
        /* The fallback gets its own spill file (created lazily on the first
         * truncated append) so the spill_path contract holds without rg. */
        int    fallback_spill_fd = -1;
        size_t fallback_spill_bytes = 0;
        bool   spill_requested = false;
        for (size_t ti = 0; ti < target_count; ti++) {
            if (!spill_requested && found >= max_results) {
                spill_requested = true;
            }
            if (spill_requested && fallback_spill_fd < 0 && spill_path[0] == '\0') {
                snprintf(spill_path, sizeof(spill_path), "/tmp/pico-agent-search-XXXXXX");
                fallback_spill_fd = mkstemp(spill_path);
                if (fallback_spill_fd < 0) {
                    spill_path[0] = '\0';
                }
            }
            coding_search_fallback_walk(ctx->workspace_root,
                                        targets[ti],
                                        pattern,
                                        case_insensitive,
                                        multiline,
                                        literal,
                                        search_mode,
                                        context_lines,
                                        1,
                                        max_results,
                                        &found,
                                        &total_matches,
                                        &truncated,
                                        matches,
                                        fallback_spill_fd,
                                        SEARCH_SPILL_MAX_BYTES,
                                        &fallback_spill_bytes,
                                        spill_path,
                                        sizeof(spill_path));
            if (found >= max_results && truncated) {
                break;
            }
        }
        if (fallback_spill_fd >= 0) {
            close(fallback_spill_fd);
        }
    }
    free(resolved_targets);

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
        char artifact_id[CODING_ARTIFACT_ID_HEX + 1] = {0};
        if (coding_artifact_store_file(ctx->user_id,
                                       ctx->session_id,
                                       spill_path,
                                       artifact_id,
                                       sizeof(artifact_id),
                                       NULL,
                                       0)) {
            csilk_json_add_string(res, "artifact_id", artifact_id);
        }
        csilk_json_add_string(
            res,
            "hint",
            artifact_id[0]
                ? "Full matches saved to spill_path and artifact_id; inspect with read_file or read_artifact."
                : "Full matches saved to spill_path; inspect with read_file or narrow search_files.");
    }
    return ai_tool_json_serialize_free(res);
}
