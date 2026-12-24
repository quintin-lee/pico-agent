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

void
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

