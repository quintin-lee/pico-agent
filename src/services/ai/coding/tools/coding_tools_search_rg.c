/**
 * @file coding_tools_search_rg.c
 * @brief rg spawn + output drain for the search_files tool, split out of
 *        coding_tools_search.c (file-size split): runs ripgrep with the
 *        resolved flags, decodes its --no-heading output into the matches
 *        array, and maintains the truncated-result spill file.
 */
#include "services/ai/coding/tools/coding_tools_search_priv.h"
#include "services/ai/policy/path_gate_priv.h"
#include "services/ai/tools/tool_helpers.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define SEARCH_SPILL_MAX_BYTES (512 * 1024)

bool
search_run_rg_and_drain(const char*            workspace_root,
                        const char* const*     targets,
                        size_t                 target_count,
                        const char*            pattern,
                        const char*            glob,
                        bool                   case_insensitive,
                        bool                   literal,
                        bool                   multiline,
                        bool                   sort_mtime,
                        int                    search_mode,
                        int                    context_lines,
                        int                    offset,
                        int                    max_results,
                        csilk_json_t**         matches_pptr,
                        int*                   total_matches,
                        bool*                  truncated,
                        char*                  spill_path,
                        size_t                 spill_path_cap)
{
    bool used_rg = false;
    csilk_json_t* matches = *matches_pptr;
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
                        if (*truncated) {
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
                            const char* rel = make_relative_display(workspace_root, line);
                            if (found >= max_results) {
                                tb_append(&spill_line, rel);
                                tb_append_n(&spill_line, "\n", 1);
                                *truncated = true;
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
                            *total_matches += cnt;
                            if (skipped < offset) {
                                skipped++;
                                continue;
                            }
                            const char* rel = make_relative_display(workspace_root, fpath);
                            char        sbuf[PATH_MAX + 32];
                            int         sn = snprintf(sbuf, sizeof(sbuf), "%s:%d\n", rel, cnt);
                            size_t      sn_len = (sn <= 0) ? 0
                                                 : ((size_t)sn >= sizeof(sbuf) ? sizeof(sbuf) - 1 : (size_t)sn);
                            if (found >= max_results) {
                                if (sn_len > 0) {
                                    tb_append_n(&spill_line, sbuf, sn_len);
                                }
                                *truncated = true;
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
                            const char* rel = make_relative_display(workspace_root, fpath);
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
                                *truncated = true;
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
                        if (*truncated && spill_fd < 0) {
                            snprintf(spill_path, spill_path_cap, "/tmp/pico-agent-search-XXXXXX");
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

    *matches_pptr = matches;
    return used_rg;
}
