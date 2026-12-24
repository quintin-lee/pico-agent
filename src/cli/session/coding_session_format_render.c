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

