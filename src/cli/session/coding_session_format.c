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

#define PICO_OSC52_MAX_BYTES     65536

/* -------------------------------------------------------------------------- */
/* Formatting, git summary, export, OSC52, model/provider checks              */
/* -------------------------------------------------------------------------- */

void
pico_cli_git_summary(const char* workspace_root,
                     char*       branch_out,
                     size_t      branch_cap,
                     int*        dirty_count_out)
{
    if (branch_out && branch_cap > 0) {
        branch_out[0] = '\0';
    }
    if (dirty_count_out) {
        *dirty_count_out = 0;
    }
    if (!workspace_root || !workspace_root[0]) {
        return;
    }
    char* br = NULL;
    char* st = NULL;
    coding_get_git_diff(workspace_root, &br, &st, NULL);
    if (branch_out && branch_cap > 0 && br) {
        snprintf(branch_out, branch_cap, "%s", br);
    }
    if (dirty_count_out && st && st[0]) {
        int         dirty = 0;
        const char* p = st;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t      len = nl ? (size_t)(nl - p) : strlen(p);
            if (len > 0) {
                dirty++;
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        *dirty_count_out = dirty;
    }
    free(br);
    free(st);
}

void
pico_cli_git_head_short(const char* workspace_root, char* out_sha, size_t cap)
{
    if (out_sha && cap > 0) {
        out_sha[0] = '\0';
    }
    if (!workspace_root || !workspace_root[0] || !out_sha || cap < 2) {
        return;
    }
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char* const argv[] = {(char*)"git",
                              (char*)"-C",
                              (char*)workspace_root,
                              (char*)"rev-parse",
                              (char*)"--short=12",
                              (char*)"HEAD",
                              NULL};
        execvp("git", argv);
        _exit(127);
    }
    close(pfd[1]);
    if (pid > 0) {
        char    buf[64] = {0};
        ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
        close(pfd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        if (n > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                             buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
                buf[--n] = '\0';
            }
            snprintf(out_sha, cap, "%s", buf);
        }
    } else {
        close(pfd[0]);
    }
}

static size_t
pico_utf8_cp_len(const char* s, size_t rem)
{
    if (rem == 0) {
        return 0;
    }
    unsigned char c = (unsigned char)s[0];
    if ((c & 0x80) == 0x00) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && rem >= 2 &&
        ((unsigned char)s[1] & 0xC0) == 0x80) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && rem >= 3 &&
        ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && rem >= 4 &&
        ((unsigned char)s[1] & 0xC0) == 0x80 &&
        ((unsigned char)s[2] & 0xC0) == 0x80 &&
        ((unsigned char)s[3] & 0xC0) == 0x80) {
        return 4;
    }
    return 1;
}

static void
pico_fmt_single_line_ellipsis(const char* src, char* out, size_t cap, size_t max_chars)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!src || !src[0]) {
        return;
    }

    size_t len = strlen(src);
    size_t i = 0;
    size_t o = 0;
    size_t chars = 0;
    size_t last_space_o = 0;
    size_t last_space_chars = 0;
    bool   in_space = true;
    bool   truncated = false;

    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!in_space) {
                if (chars >= max_chars || o + 1 >= cap) {
                    size_t k = i;
                    while (k < len && ((unsigned char)src[k] == '\r' || (unsigned char)src[k] == '\n' ||
                                       (unsigned char)src[k] == '\t' || (unsigned char)src[k] == ' ')) {
                        k++;
                    }
                    if (k < len) {
                        truncated = true;
                    }
                    break;
                }
                last_space_o = o;
                last_space_chars = chars;
                out[o++] = ' ';
                chars++;
                in_space = true;
            }
            i++;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            i++;
            continue;
        }
        size_t cplen = pico_utf8_cp_len(src + i, len - i);
        if (chars >= max_chars || o + cplen >= cap) {
            truncated = true;
            break;
        }
        memcpy(out + o, src + i, cplen);
        o += cplen;
        chars++;
        in_space = false;
        i += cplen;
    }

    while (o > 0 && out[o - 1] == ' ') {
        o--;
        if (chars > 0) {
            chars--;
        }
    }

    if (truncated) {
        if (last_space_chars > max_chars / 2 && last_space_chars + 16 >= max_chars &&
            last_space_o > 0 && last_space_o < o) {
            o = last_space_o;
            while (o > 0 && out[o - 1] == ' ') {
                o--;
            }
        }
        const char ell[3] = {(char)0xE2, (char)0x80, (char)0xA6}; /* … */
        if (cap > 3) {
            while (o + 3 >= cap && o > 0) {
                o--;
                while (o > 0 && ((unsigned char)out[o] & 0xC0) == 0x80) {
                    o--;
                }
            }
            if (o + 3 < cap) {
                memcpy(out + o, ell, 3);
                o += 3;
            }
        }
    }
    out[o] = '\0';
}

void
pico_cli_format_tool_call(const char* name,
                          const char* args_json,
                          char*       out,
                          size_t      cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    const char*   nm = (name && name[0]) ? name : "tool";
    csilk_json_t* args = (args_json && args_json[0]) ? csilk_json_parse(args_json) : NULL;
    if (!args || !csilk_json_is_object(args)) {
        csilk_json_free(args);
        pico_fmt_single_line_ellipsis(args_json ? args_json : "", out, cap, 120);
        return;
    }

    if (strcmp(nm, "read_file") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        int64_t     sl = db_get_int(args, "start_line");
        int64_t     el = db_get_int(args, "end_line");
        if (sl > 0 && el >= sl) {
            snprintf(out, cap, "%s:%lld-%lld", path ? path : "", (long long)sl, (long long)el);
        } else if (sl > 0) {
            snprintf(out, cap, "%s:%lld+", path ? path : "", (long long)sl);
        } else {
            snprintf(out, cap, "%s", path ? path : "");
        }
    } else if (strcmp(nm, "list_dir") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        snprintf(out, cap, "%s", (path && path[0]) ? path : ".");
    } else if (strcmp(nm, "file_outline") == 0) {
        const csilk_json_t* paths = csilk_json_get_array(args, "paths");
        size_t              pn = paths ? csilk_json_array_size(paths) : 0;
        if (pn > 0) {
            snprintf(out, cap, "%zu file(s)", pn);
        } else {
            const char* p = csilk_json_get_string(args, "path");
            snprintf(out, cap, "%s", (p && p[0]) ? p : "");
        }
    } else if (strcmp(nm, "search_files") == 0) {
        const char* pat = csilk_json_get_string(args, "pattern");
        const char* path = csilk_json_get_string(args, "path");
        const char* glob = csilk_json_get_string(args, "glob");
        char        pat_buf[320];
        pico_fmt_single_line_ellipsis(pat ? pat : "", pat_buf, sizeof(pat_buf), 100);
        if (glob && glob[0]) {
            snprintf(out,
                     cap,
                     "\"%s\" in %s (%s)",
                     pat_buf,
                     (path && path[0]) ? path : ".",
                     glob);
        } else {
            snprintf(out,
                     cap,
                     "\"%s\" in %s",
                     pat_buf,
                     (path && path[0]) ? path : ".");
        }
    } else if (strcmp(nm, "apply_patch") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        snprintf(out, cap, "%s", path ? path : "");
    } else if (strcmp(nm, "shell_exec") == 0 || strcmp(nm, "shell_command") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        if (!cmd || !cmd[0]) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        char        cmd_buf[512];
        pico_fmt_single_line_ellipsis(cmd ? cmd : "", cmd_buf, sizeof(cmd_buf), 160);
        snprintf(out, cap, "$ %s", cmd_buf);
    } else if (strcmp(nm, "run_checks") == 0) {
        const csilk_json_t* cmds = csilk_json_get_array(args, "commands");
        size_t              cn = cmds ? csilk_json_array_size(cmds) : 0;
        snprintf(out, cap, "%zu check(s)", cn);
    } else if (strcmp(nm, "shell_start") == 0 || strcmp(nm, "exec_command") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        if (!cmd || !cmd[0]) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        char        cmd_buf[512];
        pico_fmt_single_line_ellipsis(cmd ? cmd : "", cmd_buf, sizeof(cmd_buf), 160);
        snprintf(out, cap, "bg$ %s", cmd_buf);
    } else if (strcmp(nm, "shell_poll") == 0 || strcmp(nm, "write_stdin") == 0) {
        const char* pid = csilk_json_get_string(args, "proc_id");
        char        sid_buf[32] = {0};
        if (!pid || !pid[0]) {
            int64_t sid = db_get_int(args, "session_id");
            if (sid > 0) {
                snprintf(sid_buf, sizeof(sid_buf), "%lld", (long long)sid);
                pid = sid_buf;
            } else {
                pid = csilk_json_get_string(args, "session_id");
            }
        }
        const char* sin = csilk_json_get_string(args, "stdin_data");
        if (!sin) {
            sin = csilk_json_get_string(args, "chars");
        }
        if (sin && sin[0]) {
            snprintf(out, cap, "%s (stdin)", pid ? pid : "");
        } else {
            snprintf(out, cap, "%s", pid ? pid : "");
        }
    } else if (strcmp(nm, "shell_stop") == 0) {
        const char* pid = csilk_json_get_string(args, "proc_id");
        snprintf(out, cap, "%s", pid ? pid : "");
    } else if (strcmp(nm, "view_image") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        snprintf(out, cap, "%s", path ? path : "");
    } else if (strcmp(nm, "update_plan") == 0) {
        const csilk_json_t* arr = csilk_json_get_array(args, "plan");
        size_t              total = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        size_t              done = 0;
        const char*         active = NULL;
        for (size_t i = 0; i < total; i++) {
            const csilk_json_t* it = csilk_json_array_get(arr, i);
            const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
            const char*         step = it ? csilk_json_get_string(it, "step") : NULL;
            if (st && strcmp(st, "completed") == 0) {
                done++;
            } else if (!active && st && strcmp(st, "in_progress") == 0 && step && step[0]) {
                active = step;
            }
        }
        if (!active) {
            const char* expl = csilk_json_get_string(args, "explanation");
            if (expl && expl[0]) {
                active = expl;
            }
        }
        if (active && active[0]) {
            char step_buf[320];
            pico_fmt_single_line_ellipsis(active, step_buf, sizeof(step_buf), 96);
            snprintf(out, cap, "%zu/%zu · %s", done, total, step_buf);
        } else if (total > 0) {
            snprintf(out, cap, "%zu/%zu", done, total);
        } else {
            snprintf(out, cap, "plan");
        }
    } else if (strcmp(nm, "delegate_task") == 0 || strcmp(nm, "spawn_agent") == 0) {
        const char* task = csilk_json_get_string(args, "task");
        const char* role = csilk_json_get_string(args, "role");
        const char* mode = csilk_json_get_string(args, "mode");
        char        task_buf[448];
        pico_fmt_single_line_ellipsis(task ? task : "", task_buf, sizeof(task_buf), 140);
        snprintf(out,
                 cap,
                 "[%s%s%s]%s%s",
                 (role && role[0]) ? role : "default",
                 (mode && mode[0]) ? "/" : "",
                 (mode && mode[0]) ? mode : "",
                 task_buf[0] ? " " : "",
                 task_buf);
    } else if (strcmp(nm, "send_to_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        const char* msg = csilk_json_get_string(args, "message");
        char        msg_buf[320];
        pico_fmt_single_line_ellipsis(msg ? msg : "", msg_buf, sizeof(msg_buf), 100);
        snprintf(out, cap, "%s: %s", aid ? aid : "", msg_buf);
    } else if (strcmp(nm, "wait_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        if (aid && aid[0]) {
            snprintf(out, cap, "%s", aid);
        } else {
            csilk_json_t* ids = csilk_json_get_array(args, "agent_ids");
            size_t        cnt = (ids && csilk_json_is_array(ids)) ? csilk_json_array_size(ids) : 0;
            snprintf(out, cap, cnt > 0 ? "%zu agent(s)" : "all agents", cnt);
        }
    } else if (strcmp(nm, "list_agents") == 0) {
        bool inc = csilk_json_get_bool(args, "include_defs") != 0;
        snprintf(out, cap, "%s", inc ? "with defs" : "");
    } else if (strcmp(nm, "close_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        bool        co = csilk_json_get_bool(args, "cancel_only") != 0;
        snprintf(out, cap, "%s%s", aid ? aid : "", co ? " (cancel)" : "");
    } else if (strcmp(nm, "web_search") == 0) {
        const char* q = csilk_json_get_string(args, "query");
        char        q_buf[320];
        pico_fmt_single_line_ellipsis(q ? q : "", q_buf, sizeof(q_buf), 100);
        snprintf(out, cap, "\"%s\"", q_buf);
    } else if (strcmp(nm, "fetch_webpage") == 0) {
        const char* url = csilk_json_get_string(args, "url");
        bool        raw = csilk_json_as_bool(csilk_json_get(args, "raw"), false);
        char        url_buf[320];
        pico_fmt_single_line_ellipsis(url ? url : "", url_buf, sizeof(url_buf), 120);
        snprintf(out, cap, "%s%s", url_buf, raw ? " (raw)" : "");
    } else {
        pico_fmt_single_line_ellipsis(args_json ? args_json : "", out, cap, 120);
    }

    csilk_json_free(args);
}

void
pico_cli_format_tool_result(const char* name,
                            const char* result_json,
                            char*       out,
                            size_t      cap,
                            bool*       out_is_err)
{
    if (out_is_err) {
        *out_is_err = false;
    }
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!result_json || !result_json[0]) {
        return;
    }

    csilk_json_t* obj = csilk_json_parse(result_json);
    if (!obj || !csilk_json_is_object(obj)) {
        csilk_json_free(obj);
        snprintf(out, cap, "%zu bytes", strlen(result_json));
        return;
    }

    const char* err_s = csilk_json_get_string(obj, "error");
    if (err_s && err_s[0]) {
        if (out_is_err) {
            *out_is_err = true;
        }
        const char* reason = csilk_json_get_string(obj, "reason");
        const char* feedback = csilk_json_get_string(obj, "feedback");
        const char* extra = (reason && reason[0]) ? reason : feedback;
        if (extra && extra[0]) {
            snprintf(out, cap, "%s: %s", err_s, extra);
        } else {
            snprintf(out, cap, "%s", err_s);
        }
        csilk_json_free(obj);
        return;
    }

    const char* nm = name ? name : "";
    if (strcmp(nm, "read_file") == 0) {
        int64_t sl = db_get_int(obj, "start_line");
        int64_t el = db_get_int(obj, "end_line");
        int64_t tot = db_get_int(obj, "total_lines");
        bool    tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out,
                 cap,
                 "lines %lld-%lld of %lld%s",
                 (long long)sl,
                 (long long)el,
                 (long long)tot,
                 tr ? " (truncated)" : "");
    } else if (strcmp(nm, "list_dir") == 0) {
        csilk_json_t* entries = csilk_json_get(obj, "entries");
        size_t        cnt = (entries && csilk_json_is_array(entries))
                                ? csilk_json_array_size(entries)
                                : 0;
        bool          tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out, cap, "%zu entries%s", cnt, tr ? " (truncated)" : "");
    } else if (strcmp(nm, "file_outline") == 0) {
        int64_t cnt = db_get_int(obj, "count");
        snprintf(out, cap, "%lld file(s) outlined", (long long)cnt);
    } else if (strcmp(nm, "search_files") == 0) {
        csilk_json_t* matches = csilk_json_get(obj, "matches");
        size_t        cnt = (matches && csilk_json_is_array(matches))
                                ? csilk_json_array_size(matches)
                                : 0;
        bool          tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out, cap, "%zu matches%s", cnt, tr ? " (truncated)" : "");
    } else if (strcmp(nm, "apply_patch") == 0) {
        int64_t add = db_get_int(obj, "lines_added");
        int64_t rem = db_get_int(obj, "lines_removed");
        bool    cr = (csilk_json_get_bool(obj, "created") != 0);
        snprintf(out,
                 cap,
                 "+%lld -%lld lines%s",
                 (long long)add,
                 (long long)rem,
                 cr ? " (created)" : "");
    } else if (strcmp(nm, "run_checks") == 0) {
        int64_t p = db_get_int(obj, "passed");
        int64_t f = db_get_int(obj, "failed");
        int64_t sk = db_get_int(obj, "skipped");
        bool    cn = (csilk_json_get_bool(obj, "cancelled") != 0);
        if ((f > 0 || cn) && out_is_err) {
            *out_is_err = true;
        }
        snprintf(out,
                 cap,
                 "%lld passed, %lld failed%s%s",
                 (long long)p,
                 (long long)f,
                 sk > 0 ? ", skipped" : "",
                 cn ? " (cancelled)" : "");
    } else if (strcmp(nm, "shell_exec") == 0 || strcmp(nm, "shell_command") == 0) {
        int64_t ec = db_get_int(obj, "exit_code");
        bool    to = (csilk_json_get_bool(obj, "timed_out") != 0);
        bool    cn = (csilk_json_get_bool(obj, "cancelled") != 0);
        bool    tr = (csilk_json_get_bool(obj, "truncated") != 0);
        if (to || cn || ec != 0) {
            if (out_is_err) {
                *out_is_err = true;
            }
        }
        snprintf(out,
                 cap,
                 "exit %lld%s%s%s",
                 (long long)ec,
                 to ? " (timed out)" : "",
                 cn ? " (cancelled)" : "",
                 tr ? " (truncated)" : "");
    } else if (strcmp(nm, "shell_start") == 0 || strcmp(nm, "shell_poll") == 0 ||
               strcmp(nm, "exec_command") == 0 || strcmp(nm, "write_stdin") == 0) {
        const char* pid = csilk_json_get_string(obj, "proc_id");
        bool        run = csilk_json_as_bool(csilk_json_get(obj, "running"), false);
        int64_t     ec = db_get_int(obj, "exit_code");
        const char* output = csilk_json_get_string(obj, "output");
        if (run) {
            snprintf(out, cap, "%s running (%zu B)", pid ? pid : "", output ? strlen(output) : 0);
        } else {
            snprintf(out, cap, "%s exit %lld (%zu B)", pid ? pid : "", (long long)ec, output ? strlen(output) : 0);
        }
    } else if (strcmp(nm, "shell_stop") == 0) {
        const char* pid = csilk_json_get_string(obj, "proc_id");
        snprintf(out, cap, "%s stopped", pid ? pid : "");
    } else if (strcmp(nm, "view_image") == 0) {
        const char* an = csilk_json_get_string(obj, "analysis");
        snprintf(out, cap, "analyzed (%zu B)", an ? strlen(an) : 0);
    } else if (strcmp(nm, "update_plan") == 0) {
        int64_t steps = db_get_int(obj, "steps");
        int64_t done = db_get_int(obj, "completed");
        snprintf(out, cap, "%lld/%lld completed", (long long)done, (long long)steps);
    } else if (strcmp(nm, "delegate_task") == 0 || strcmp(nm, "spawn_agent") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        const char* st = csilk_json_get_string(obj, "status");
        int64_t     it = db_get_int(obj, "iterations");
        int64_t     tc = db_get_int(obj, "tool_calls");
        const char* mode = csilk_json_get_string(obj, "mode");
        if (st && strcmp(st, "running") == 0) {
            snprintf(out, cap, "%s %s (%s)", aid ? aid : "", st, mode ? mode : "read-only");
        } else {
            snprintf(out,
                     cap,
                     "%s%s%s · %lld turns · %lld tools",
                     aid ? aid : "",
                     aid && aid[0] ? " " : "",
                     mode ? mode : "read-only",
                     (long long)it,
                     (long long)tc);
        }
    } else if (strcmp(nm, "send_to_agent") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        const char* st = csilk_json_get_string(obj, "status");
        bool        steered = csilk_json_as_bool(csilk_json_get(obj, "steered"), false);
        snprintf(out,
                 cap,
                 "%s %s%s",
                 aid ? aid : "",
                 st ? st : "ok",
                 steered ? " (steered)" : "");
    } else if (strcmp(nm, "wait_agent") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "agents");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        bool          to = csilk_json_as_bool(csilk_json_get(obj, "timed_out"), false);
        snprintf(out, cap, "%zu agent(s)%s", cnt, to ? " (timed out)" : "");
    } else if (strcmp(nm, "list_agents") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "agents");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        snprintf(out, cap, "%zu agent(s)", cnt);
    } else if (strcmp(nm, "close_agent") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        const char* act = csilk_json_get_string(obj, "action");
        snprintf(out, cap, "%s %s", aid ? aid : "", act ? act : "closed");
    } else if (strcmp(nm, "web_search") == 0) {
        csilk_json_t* items = csilk_json_get(obj, "results");
        size_t        cnt = (items && csilk_json_is_array(items)) ? csilk_json_array_size(items) : 0;
        bool          cached = csilk_json_as_bool(csilk_json_get(obj, "cached"), false);
        const char*   src = csilk_json_get_string(obj, "source");
        if (cached) {
            snprintf(out, cap, "%zu result(s) [cached]", cnt);
        } else if (src && src[0] && strcmp(src, "none") != 0) {
            snprintf(out, cap, "%zu result(s) [%s]", cnt, src);
        } else {
            snprintf(out, cap, "%zu result(s)", cnt);
        }
    } else if (strcmp(nm, "fetch_webpage") == 0) {
        const char* c = csilk_json_get_string(obj, "content");
        const char* title = csilk_json_get_string(obj, "title");
        const char* src = csilk_json_get_string(obj, "source");
        bool        trunc = csilk_json_as_bool(csilk_json_get(obj, "truncated"), false);
        size_t      clen = c ? strlen(c) : 0;
        char        src_tag[40] = {0};
        if (src && src[0]) {
            snprintf(src_tag, sizeof(src_tag), " [%s]", src);
        }
        if (title && title[0]) {
            char tbuf[192];
            pico_fmt_single_line_ellipsis(title, tbuf, sizeof(tbuf), 64);
            snprintf(out,
                     cap,
                     "%s · %zu chars%s%s",
                     tbuf,
                     clen,
                     trunc ? " (truncated)" : "",
                     src_tag);
        } else {
            snprintf(out,
                     cap,
                     "%zu chars fetched%s%s",
                     clen,
                     trunc ? " (truncated)" : "",
                     src_tag);
        }
    } else {
        snprintf(out, cap, "%zu bytes", strlen(result_json));
    }

    csilk_json_free(obj);
}

int
pico_cli_export_markdown(const char*         out_path,
                         const char*         workspace_root,
                         const char*         model,
                         const csilk_json_t* history)
{
    if (!out_path || !out_path[0]) {
        return -1;
    }
    pico_cs_buf_t sb = {0};
    pico_cs_buf_append(&sb, "# pico-agent Session\n\n");
    if (workspace_root && workspace_root[0]) {
        pico_cs_buf_append(&sb, "- Workspace: `");
        pico_cs_buf_append(&sb, workspace_root);
        pico_cs_buf_append(&sb, "`\n");
    }
    if (model && model[0]) {
        pico_cs_buf_append(&sb, "- Model: `");
        pico_cs_buf_append(&sb, model);
        pico_cs_buf_append(&sb, "`\n");
    }
    pico_cs_buf_append(&sb, "\n---\n\n");

    if (history && csilk_json_is_array(history)) {
        size_t n = csilk_json_array_size(history);
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* m = csilk_json_array_get(history, i);
            const char*   role = m ? csilk_json_get_string(m, "role") : NULL;
            const char*   content = m ? csilk_json_get_string(m, "content") : NULL;
            if (!role) {
                continue;
            }
            if (strcmp(role, "user") == 0) {
                pico_cs_buf_append(&sb, "## User\n\n");
            } else if (strcmp(role, "assistant") == 0) {
                pico_cs_buf_append(&sb, "## Assistant\n\n");
            } else {
                pico_cs_buf_append(&sb, "## ");
                pico_cs_buf_append(&sb, role);
                pico_cs_buf_append(&sb, "\n\n");
            }
            if (content) {
                pico_cs_buf_append(&sb, content);
            }
            pico_cs_buf_append(&sb, "\n\n");
        }
    }

    int rc = pico_cs_write_file_atomic_mode(out_path, sb.data ? sb.data : "", sb.len, 0644);
    free(sb.data);
    return rc;
}

void
pico_cli_osc52_copy(const char* text, size_t len)
{
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!text || len == 0) {
        return;
    }
    if (len > PICO_OSC52_MAX_BYTES) {
        len = PICO_OSC52_MAX_BYTES;
    }
    size_t      b64_len = ((len + 2) / 3) * 4;
    const char* tmux = getenv("TMUX");
    bool        in_tmux = (tmux && tmux[0] != '\0');
    char*       buf = (char*)malloc(b64_len + 48);
    if (!buf) {
        return;
    }
    size_t pos = 0;
    if (in_tmux) {
        memcpy(buf + pos, "\x1bPtmux;\x1b", 8);
        pos += 8;
    }
    memcpy(buf + pos, "\x1b]52;c;", 7);
    pos += 7;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = ((unsigned)(unsigned char)text[i]) << 16;
        if (i + 1 < len) {
            v |= ((unsigned)(unsigned char)text[i + 1]) << 8;
        }
        if (i + 2 < len) {
            v |= (unsigned)(unsigned char)text[i + 2];
        }
        buf[pos++] = k_b64[(v >> 18) & 0x3F];
        buf[pos++] = k_b64[(v >> 12) & 0x3F];
        buf[pos++] = (i + 1 < len) ? k_b64[(v >> 6) & 0x3F] : '=';
        buf[pos++] = (i + 2 < len) ? k_b64[v & 0x3F] : '=';
    }
    buf[pos++] = '\x07';
    if (in_tmux) {
        memcpy(buf + pos, "\x1b\\", 2);
        pos += 2;
    }
    ssize_t ignored = write(STDOUT_FILENO, buf, pos);
    (void)ignored;
    free(buf);
}

size_t
pico_cli_estimate_history_tokens(const csilk_json_t* history)
{
    return coding_compact_estimate_history_tokens(history);
}

void
pico_cli_format_models_list(const char* active_provider,
                            const char* active_model,
                            char*       out,
                            size_t      cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    ai_config_t* cfg = ai_config_acquire();
    if (!cfg || cfg->provider_count <= 0) {
        if (cfg) {
            ai_config_release(cfg);
        }
        snprintf(out, cap, "No AI providers configured.");
        return;
    }

    const char* eff_prov = (active_provider && active_provider[0])
                               ? active_provider
                               : cfg->default_provider;
    const char* eff_model = (active_model && active_model[0])
                                ? active_model
                                : cfg->default_model;

    pico_cs_buf_t sb = {0};
    pico_cs_buf_append(&sb, "Configured providers & models:\n");
    for (int i = 0; i < cfg->provider_count; i++) {
        const ai_provider_t* p = &cfg->providers[i];
        bool                 is_p = (eff_prov && strcmp(p->id, eff_prov) == 0);
        char                 hdr[256];
        snprintf(hdr,
                 sizeof(hdr),
                 "  %s %s (%s)\n",
                 is_p ? "*" : " ",
                 p->id,
                 ai_provider_resolve_driver(p));
        pico_cs_buf_append(&sb, hdr);
        for (int j = 0; j < p->model_count; j++) {
            const char* m = p->models[j];
            if (!m || !m[0]) {
                continue;
            }
            bool is_m = is_p && eff_model && strcmp(m, eff_model) == 0;
            char line[256];
            snprintf(line, sizeof(line), "      %s %s/%s\n", is_m ? "*" : "-", p->id, m);
            pico_cs_buf_append(&sb, line);
        }
    }
    ai_config_release(cfg);

    snprintf(out, cap, "%s", sb.data ? sb.data : "");
    free(sb.data);
}

bool
pico_cli_check_provider_ready(const char* provider_override,
                              char*       out_provider,
                              size_t      prov_cap,
                              char*       out_model,
                              size_t      model_cap,
                              char*       out_warn,
                              size_t      warn_cap)
{
    if (out_provider && prov_cap > 0) {
        out_provider[0] = '\0';
    }
    if (out_model && model_cap > 0) {
        out_model[0] = '\0';
    }
    if (out_warn && warn_cap > 0) {
        out_warn[0] = '\0';
    }

    ai_config_t* cfg = ai_config_acquire();
    if (!cfg) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "No AI config loaded. Create config/ai.json or ~/.pico-agent/ai.json, or pass --config.");
        }
        return false;
    }

    ai_provider_t* prov = NULL;
    if (provider_override && provider_override[0]) {
        prov = ai_config_find_provider(cfg, provider_override);
    }
    if (!prov) {
        prov = ai_config_default_provider(cfg);
    }
    if (!prov) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "Default AI provider '%s' not found in config.",
                     (provider_override && provider_override[0]) ? provider_override
                                                                 : cfg->default_provider);
        }
        ai_config_release(cfg);
        return false;
    }

    if (out_provider && prov_cap > 0) {
        snprintf(out_provider, prov_cap, "%s", prov->id);
    }
    if (out_model && model_cap > 0) {
        const char* m = cfg->default_model[0]
                            ? cfg->default_model
                            : ((prov->models && prov->model_count > 0 && prov->models[0])
                                   ? prov->models[0]
                                   : "");
        snprintf(out_model, model_cap, "%s", m);
    }

    const char* dname = ai_provider_resolve_driver(prov);
    bool        is_ollama = (strcmp(dname, "ollama") == 0);
    char        key_buf[512] = {0};
    bool        has_key = (ai_provider_resolve_api_key(prov, key_buf, sizeof(key_buf)) == 0);
    explicit_bzero(key_buf, sizeof(key_buf));

    ai_config_release(cfg);

    if (!has_key && !is_ollama) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "Provider '%s' has no API key configured. Set AI_API_KEY env var or api_key in ai.json.",
                     prov->id);
        }
        return false;
    }
    return true;
}

void
pico_cli_fire_notify(const char* notify_cmd,
                     const char* session_id,
                     const char* workspace_root,
                     const char* status,
                     int         total_tokens,
                     const char* last_message,
                     bool        wait_bounded)
{
    if (!notify_cmd || !notify_cmd[0]) {
        return;
    }
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_string(obj, "event", "turn_complete");
    csilk_json_add_string(obj, "session_id", session_id ? session_id : "");
    csilk_json_add_string(obj, "workspace", workspace_root ? workspace_root : "");
    csilk_json_add_string(obj, "status", status ? status : "ok");
    csilk_json_add_number(obj, "total_tokens", (double)total_tokens);
    char snip[513] = {0};
    if (last_message && last_message[0]) {
        size_t len = strlen(last_message);
        if (len > 512) {
            len = 512;
            while (len > 0 && ((unsigned char)last_message[len] & 0xC0) == 0x80) {
                len--;
            }
        }
        memcpy(snip, last_message, len);
        snip[len] = '\0';
    }
    csilk_json_add_string(obj, "last_message", snip);
    char* payload = csilk_json_serialize(obj, NULL);
    csilk_json_free(obj);
    if (!payload) {
        return;
    }

    char cmd_copy[512];
    snprintf(cmd_copy, sizeof(cmd_copy), "%s", notify_cmd);

    pid_t pid = fork();
    if (pid == 0) {
        (void)setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execl("/bin/sh", "sh", "-c", cmd_copy, "pico-notify", payload, (char*)NULL);
        _exit(127);
    }
    free(payload);

    if (pid > 0 && wait_bounded) {
        int st = 0;
        for (int i = 0; i < 30; i++) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || w < 0) {
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L};
            nanosleep(&ts, NULL);
        }
    }
}
