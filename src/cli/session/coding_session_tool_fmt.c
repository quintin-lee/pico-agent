#include "cli/session/coding_session_priv.h"

#include "common/db.h"

#include <stdio.h>
#include <string.h>

static void
format_agent_send_args(const csilk_json_t* args, char* out, size_t cap)
{
    const char* aid = csilk_json_get_string(args, "agent_id");
    if (!aid || !aid[0]) {
        aid = csilk_json_get_string(args, "id");
    }
    const char* msg = csilk_json_get_string(args, "message");
    char        msg_buf[320];
    pico_fmt_single_line_ellipsis(msg ? msg : "", msg_buf, sizeof(msg_buf), 100);
    if (aid && aid[0] && msg_buf[0]) {
        snprintf(out, cap, "%s: %s", aid, msg_buf);
    } else if (aid && aid[0]) {
        snprintf(out, cap, "%s", aid);
    } else {
        snprintf(out, cap, "%s", msg_buf);
    }
}

static void
format_run_checks_args(const csilk_json_t* args, char* out, size_t cap)
{
    const csilk_json_t* cmds = csilk_json_get_array(args, "commands");
    size_t              cn = (cmds && csilk_json_is_array(cmds)) ? csilk_json_array_size(cmds) : 0;
    if (cn == 0) {
        snprintf(out, cap, "0 checks");
        return;
    }
    if (cn > 3) {
        snprintf(out, cap, "%zu checks", cn);
        return;
    }
    size_t pos = 0;
    for (size_t i = 0; i < cn && pos + 1 < cap; i++) {
        const csilk_json_t* it = csilk_json_array_get(cmds, i);
        const char*         lbl = it ? csilk_json_get_string(it, "name") : NULL;
        if (!lbl || !lbl[0]) {
            lbl = it ? csilk_json_get_string(it, "command") : NULL;
        }
        char lbuf[96];
        pico_fmt_single_line_ellipsis(lbl ? lbl : "check", lbuf, sizeof(lbuf), 32);
        int w = snprintf(out + pos, cap - pos, "%s%s", i > 0 ? ", " : "", lbuf);
        if (w < 0 || (size_t)w >= cap - pos) {
            break;
        }
        pos += (size_t)w;
    }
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
        size_t              pn = (paths && csilk_json_is_array(paths)) ? csilk_json_array_size(paths) : 0;
        if (pn == 1) {
            const csilk_json_t* p0 = csilk_json_array_get(paths, 0);
            const char*         s0 = (p0 && csilk_json_is_string(p0)) ? csilk_json_string_value(p0) : NULL;
            snprintf(out, cap, "%s", (s0 && s0[0]) ? s0 : "1 file");
        } else if (pn > 1) {
            const csilk_json_t* p0 = csilk_json_array_get(paths, 0);
            const char*         s0 = (p0 && csilk_json_is_string(p0)) ? csilk_json_string_value(p0) : NULL;
            if (s0 && s0[0]) {
                snprintf(out, cap, "%s +%zu more", s0, pn - 1);
            } else {
                snprintf(out, cap, "%zu files", pn);
            }
        } else {
            const char* p = csilk_json_get_string(args, "path");
            snprintf(out, cap, "%s", (p && p[0]) ? p : "");
        }
    } else if (strcmp(nm, "lsp_query") == 0) {
        const char* act = csilk_json_get_string(args, "action");
        const char* path = csilk_json_get_string(args, "path");
        const char* sym = csilk_json_get_string(args, "symbol");
        const char* q = csilk_json_get_string(args, "query");
        int64_t     ln = db_get_int(args, "line");
        if (path && path[0] && ln > 0 && sym && sym[0]) {
            snprintf(out, cap, "%s %s:%lld (%s)", act ? act : "", path, (long long)ln, sym);
        } else if (path && path[0] && ln > 0) {
            snprintf(out, cap, "%s %s:%lld", act ? act : "", path, (long long)ln);
        } else if (path && path[0]) {
            snprintf(out, cap, "%s %s", act ? act : "", path);
        } else if (q && q[0]) {
            snprintf(out, cap, "%s \"%s\"", act ? act : "", q);
        } else {
            snprintf(out, cap, "%s", act ? act : "");
        }
    } else if (strcmp(nm, "find_files") == 0) {
        const char* pat = csilk_json_get_string(args, "pattern");
        const char* path = csilk_json_get_string(args, "path");
        char        pat_buf[256];
        pico_fmt_single_line_ellipsis(pat ? pat : "*", pat_buf, sizeof(pat_buf), 80);
        if (path && path[0] && strcmp(path, ".") != 0) {
            snprintf(out, cap, "\"%s\" in %s", pat_buf, path);
        } else {
            snprintf(out, cap, "\"%s\"", pat_buf);
        }
    } else if (strcmp(nm, "search_files") == 0) {
        const char* pat = csilk_json_get_string(args, "pattern");
        const char* path = csilk_json_get_string(args, "path");
        const char* glob = csilk_json_get_string(args, "glob");
        char        pat_buf[320];
        pico_fmt_single_line_ellipsis(pat ? pat : "", pat_buf, sizeof(pat_buf), 100);
        if (glob && glob[0]) {
            snprintf(out, cap, "\"%s\" in %s (%s)", pat_buf, (path && path[0]) ? path : ".", glob);
        } else {
            snprintf(out, cap, "\"%s\" in %s", pat_buf, (path && path[0]) ? path : ".");
        }
    } else if (strcmp(nm, "apply_patch") == 0) {
        const char* path = csilk_json_get_string(args, "path");
        snprintf(out, cap, "%s", path ? path : "");
    } else if (strcmp(nm, "shell_exec") == 0 || strcmp(nm, "shell_command") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        if (!cmd || !cmd[0]) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        char cmd_buf[512];
        pico_fmt_single_line_ellipsis(cmd ? cmd : "", cmd_buf, sizeof(cmd_buf), 160);
        snprintf(out, cap, "$ %s", cmd_buf);
    } else if (strcmp(nm, "run_checks") == 0) {
        format_run_checks_args(args, out, cap);
    } else if (strcmp(nm, "shell_start") == 0 || strcmp(nm, "exec_command") == 0) {
        const char* cmd = csilk_json_get_string(args, "command");
        if (!cmd || !cmd[0]) {
            cmd = csilk_json_get_string(args, "cmd");
        }
        char cmd_buf[512];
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
    } else if (strcmp(nm, "send_to_agent") == 0 || strcmp(nm, "send_input") == 0) {
        format_agent_send_args(args, out, cap);
    } else if (strcmp(nm, "wait_agent") == 0 || strcmp(nm, "wait") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        if (!aid || !aid[0]) {
            aid = csilk_json_get_string(args, "id");
        }
        if (aid && aid[0]) {
            snprintf(out, cap, "%s", aid);
        } else {
            csilk_json_t* ids = csilk_json_get_array(args, "agent_ids");
            if (!ids || !csilk_json_is_array(ids)) {
                ids = csilk_json_get_array(args, "ids");
            }
            size_t cnt = (ids && csilk_json_is_array(ids)) ? csilk_json_array_size(ids) : 0;
            snprintf(out, cap, cnt > 0 ? "%zu agent(s)" : "all agents", cnt);
        }
    } else if (strcmp(nm, "resume_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "id");
        const char* msg = csilk_json_get_string(args, "message");
        if (msg && msg[0]) {
            char msg_buf[256];
            pico_fmt_single_line_ellipsis(msg, msg_buf, sizeof(msg_buf), 90);
            snprintf(out, cap, "%s: %s", aid ? aid : "", msg_buf);
        } else {
            snprintf(out, cap, "%s", aid ? aid : "");
        }
    } else if (strcmp(nm, "spawn_agents_on_csv") == 0) {
        const char* csv = csilk_json_get_string(args, "csv_path");
        const char* ins = csilk_json_get_string(args, "instruction");
        if (ins && ins[0]) {
            char ins_buf[220];
            pico_fmt_single_line_ellipsis(ins, ins_buf, sizeof(ins_buf), 72);
            snprintf(out, cap, "%s · %s", csv ? csv : "", ins_buf);
        } else {
            snprintf(out, cap, "%s", csv ? csv : "");
        }
    } else if (strcmp(nm, "list_agents") == 0) {
        bool inc = csilk_json_get_bool(args, "include_defs") != 0;
        snprintf(out, cap, "%s", inc ? "with defs" : "");
    } else if (strcmp(nm, "close_agent") == 0) {
        const char* aid = csilk_json_get_string(args, "agent_id");
        bool        co = csilk_json_get_bool(args, "cancel_only") != 0;
        snprintf(out, cap, "%s%s", aid ? aid : "", co ? " (cancel)" : "");
    } else if (strcmp(nm, "request_user_input") == 0) {
        const csilk_json_t* qs = csilk_json_get_array(args, "questions");
        size_t              qn = (qs && csilk_json_is_array(qs)) ? csilk_json_array_size(qs) : 0;
        if (qn > 0) {
            const csilk_json_t* q0 = csilk_json_array_get(qs, 0);
            const char*         hdr = q0 ? csilk_json_get_string(q0, "header") : NULL;
            if (!hdr || !hdr[0]) {
                hdr = q0 ? csilk_json_get_string(q0, "question") : NULL;
            }
            char hbuf[180];
            pico_fmt_single_line_ellipsis(hdr ? hdr : "", hbuf, sizeof(hbuf), 64);
            if (qn == 1 && hbuf[0]) {
                snprintf(out, cap, "%s", hbuf);
            } else if (hbuf[0]) {
                snprintf(out, cap, "%zu question(s) · %s", qn, hbuf);
            } else {
                snprintf(out, cap, "%zu question(s)", qn);
            }
        } else {
            snprintf(out, cap, "questions");
        }
    } else if (strcmp(nm, "list_mcp_resources") == 0 ||
               strcmp(nm, "list_mcp_resource_templates") == 0) {
        const char* srv = csilk_json_get_string(args, "server");
        snprintf(out, cap, "%s", (srv && srv[0]) ? srv : "all servers");
    } else if (strcmp(nm, "read_mcp_resource") == 0) {
        const char* srv = csilk_json_get_string(args, "server");
        const char* uri = csilk_json_get_string(args, "uri");
        snprintf(out, cap, "%s %s", srv ? srv : "", uri ? uri : "");
    } else if (strcmp(nm, "save_memory") == 0) {
        const char* scope = csilk_json_get_string(args, "scope");
        const char* cat = csilk_json_get_string(args, "category");
        const char* content = csilk_json_get_string(args, "content");
        char        cbuf[256];
        pico_fmt_single_line_ellipsis(content ? content : "", cbuf, sizeof(cbuf), 88);
        if (cat && cat[0]) {
            snprintf(out, cap, "[%s/%s] %s", (scope && scope[0]) ? scope : "workspace", cat, cbuf);
        } else {
            snprintf(out, cap, "[%s] %s", (scope && scope[0]) ? scope : "workspace", cbuf);
        }
    } else if (strcmp(nm, "list_memories") == 0) {
        const csilk_json_t* ig = csilk_json_get(args, "include_global");
        bool                inc = ig ? (csilk_json_as_bool(ig, true) != 0) : true;
        snprintf(out, cap, "%s", inc ? "all" : "workspace only");
    } else if (strcmp(nm, "forget_memory") == 0) {
        const char* mid = csilk_json_get_string(args, "id");
        snprintf(out, cap, "%s", mid ? mid : "");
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
