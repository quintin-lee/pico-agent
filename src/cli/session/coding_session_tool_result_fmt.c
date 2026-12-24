#include "cli/session/coding_session_priv.h"

#include "common/db.h"

#include <stdio.h>
#include <string.h>

static void
format_agent_result(const csilk_json_t* obj, char* out, size_t cap)
{
    const char* aid = csilk_json_get_string(obj, "agent_id");
    if (!aid || !aid[0]) {
        aid = csilk_json_get_string(obj, "id");
    }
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
        const char* message = csilk_json_get_string(obj, "message");
        const char* extra = (reason && reason[0]) ? reason : ((feedback && feedback[0]) ? feedback : message);
        if (extra && extra[0]) {
            snprintf(out, cap, "%s: %s", err_s, extra);
        } else {
            snprintf(out, cap, "%s", err_s);
        }
        csilk_json_free(obj);
        return;
    }

    const csilk_json_t* ok_j = csilk_json_get(obj, "ok");
    const csilk_json_t* is_err_j = csilk_json_get(obj, "is_error");
    bool                explicit_fail =
        (ok_j && csilk_json_as_bool(ok_j, true) == false) ||
        (is_err_j && csilk_json_as_bool(is_err_j, false) == true);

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
        size_t        cnt = (entries && csilk_json_is_array(entries)) ? csilk_json_array_size(entries) : 0;
        bool          tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out, cap, "%zu entries%s", cnt, tr ? " (truncated)" : "");
    } else if (strcmp(nm, "find_files") == 0) {
        csilk_json_t* files = csilk_json_get(obj, "files");
        size_t        cnt = (files && csilk_json_is_array(files)) ? csilk_json_array_size(files) : 0;
        bool          tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out, cap, "%zu file(s)%s", cnt, tr ? " (truncated)" : "");
    } else if (strcmp(nm, "file_outline") == 0) {
        int64_t cnt = db_get_int(obj, "count");
        snprintf(out, cap, "%lld file(s) outlined", (long long)cnt);
    } else if (strcmp(nm, "lsp_query") == 0) {
        bool avail = (csilk_json_get_bool(obj, "available") != 0);
        const char* act = csilk_json_get_string(obj, "action");
        if (!avail) {
            snprintf(out, cap, "unavailable");
        } else if (act && strcmp(act, "hover") == 0) {
            const char* hv = csilk_json_get_string(obj, "hover");
            snprintf(out, cap, (hv && hv[0]) ? "hover ok" : "no hover");
        } else if (act && strcmp(act, "references") == 0) {
            int64_t tot = db_get_int(obj, "total");
            snprintf(out, cap, "%lld ref(s)", (long long)tot);
        } else if (act && strcmp(act, "symbols") == 0) {
            int64_t cnt = csilk_json_get(obj, "total") ? db_get_int(obj, "total") : db_get_int(obj, "count");
            snprintf(out, cap, "%lld symbol(s)", (long long)cnt);
        } else if (act && strcmp(act, "diagnostics") == 0) {
            int64_t cnt = db_get_int(obj, "count");
            snprintf(out, cap, "%lld diagnostic(s)", (long long)cnt);
        } else {
            int64_t cnt = db_get_int(obj, "count");
            snprintf(out, cap, "%lld result(s)", (long long)cnt);
        }
    } else if (strcmp(nm, "search_files") == 0) {
        csilk_json_t* matches = csilk_json_get(obj, "matches");
        size_t        cnt = (matches && csilk_json_is_array(matches)) ? csilk_json_array_size(matches) : 0;
        bool          tr = (csilk_json_get_bool(obj, "truncated") != 0);
        snprintf(out, cap, "%zu matches%s", cnt, tr ? " (truncated)" : "");
    } else if (strcmp(nm, "apply_patch") == 0) {
        bool          del = (csilk_json_get_bool(obj, "deleted") != 0);
        bool          cr = (csilk_json_get_bool(obj, "created") != 0);
        int64_t       add = db_get_int(obj, "lines_added");
        int64_t       rem = db_get_int(obj, "lines_removed");
        csilk_json_t* files = csilk_json_get_array(obj, "files");
        size_t        fcnt = (files && csilk_json_is_array(files)) ? csilk_json_array_size(files) : 0;
        if (del) {
            snprintf(out, cap, "deleted");
        } else if (fcnt > 1) {
            snprintf(out, cap, "%zu files (+%lld -%lld)", fcnt, (long long)add, (long long)rem);
        } else {
            snprintf(out,
                     cap,
                     "+%lld -%lld lines%s",
                     (long long)add,
                     (long long)rem,
                     cr ? " (created)" : "");
        }
    } else if (strcmp(nm, "run_checks") == 0) {
        int64_t p = db_get_int(obj, "passed");
        int64_t f = db_get_int(obj, "failed");
        int64_t sk = db_get_int(obj, "skipped");
        bool    cn = (csilk_json_get_bool(obj, "cancelled") != 0);
        if ((f > 0 || cn) && out_is_err) {
            *out_is_err = true;
        }
        if (sk > 0) {
            snprintf(out,
                     cap,
                     "%lld passed, %lld failed, %lld skipped%s",
                     (long long)p,
                     (long long)f,
                     (long long)sk,
                     cn ? " (cancelled)" : "");
        } else {
            snprintf(out,
                     cap,
                     "%lld passed, %lld failed%s",
                     (long long)p,
                     (long long)f,
                     cn ? " (cancelled)" : "");
        }
    } else if (strcmp(nm, "shell_exec") == 0 || strcmp(nm, "shell_command") == 0) {
        int64_t ec = db_get_int(obj, "exit_code");
        bool    to = (csilk_json_get_bool(obj, "timed_out") != 0);
        bool    cn = (csilk_json_get_bool(obj, "cancelled") != 0);
        bool    tr = (csilk_json_get_bool(obj, "truncated") != 0);
        if ((to || cn || ec != 0) && out_is_err) {
            *out_is_err = true;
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
        if (!run && ec != 0 && out_is_err) {
            *out_is_err = true;
        }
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
    } else if (strcmp(nm, "request_user_input") == 0) {
        bool cancelled = csilk_json_as_bool(csilk_json_get(obj, "cancelled"), false);
        if (cancelled) {
            snprintf(out, cap, "cancelled");
        } else {
            csilk_json_t* ans = csilk_json_get(obj, "answers");
            size_t        cnt = 0;
            if (ans && csilk_json_is_object(ans)) {
                cnt = csilk_json_object_size(ans);
            } else if (ans && csilk_json_is_array(ans)) {
                cnt = csilk_json_array_size(ans);
            }
            snprintf(out, cap, "%zu answer(s)", cnt);
        }
    } else if (strcmp(nm, "delegate_task") == 0 || strcmp(nm, "spawn_agent") == 0 ||
               strcmp(nm, "resume_agent") == 0) {
        format_agent_result(obj, out, cap);
    } else if (strcmp(nm, "send_to_agent") == 0 || strcmp(nm, "send_input") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        if (!aid || !aid[0]) {
            aid = csilk_json_get_string(obj, "id");
        }
        const char* st = csilk_json_get_string(obj, "status");
        bool        steered = csilk_json_as_bool(csilk_json_get(obj, "steered"), false);
        snprintf(out, cap, "%s %s%s", aid ? aid : "", st ? st : "ok", steered ? " (steered)" : "");
    } else if (strcmp(nm, "wait_agent") == 0 || strcmp(nm, "wait") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "agents");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        bool          to = csilk_json_as_bool(csilk_json_get(obj, "timed_out"), false);
        snprintf(out, cap, "%zu agent(s)%s", cnt, to ? " (timed out)" : "");
    } else if (strcmp(nm, "spawn_agents_on_csv") == 0) {
        int64_t comp = db_get_int(obj, "completed");
        int64_t fail = db_get_int(obj, "failed");
        int64_t tot = db_get_int(obj, "total");
        if (fail > 0 && out_is_err) {
            *out_is_err = true;
        }
        if (tot > 0) {
            snprintf(out, cap, "%lld/%lld completed%s", (long long)comp, (long long)tot, fail > 0 ? " (with failures)" : "");
        } else {
            const char* st = csilk_json_get_string(obj, "status");
            snprintf(out, cap, "%s", (st && st[0]) ? st : "done");
        }
    } else if (strcmp(nm, "list_agents") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "agents");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        snprintf(out, cap, "%zu agent(s)", cnt);
    } else if (strcmp(nm, "close_agent") == 0) {
        const char* aid = csilk_json_get_string(obj, "agent_id");
        const char* act = csilk_json_get_string(obj, "action");
        snprintf(out, cap, "%s %s", aid ? aid : "", act ? act : "closed");
    } else if (strcmp(nm, "list_mcp_resources") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "resources");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        snprintf(out, cap, "%zu resource(s)", cnt);
    } else if (strcmp(nm, "list_mcp_resource_templates") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "templates");
        if (!arr || !csilk_json_is_array(arr)) {
            arr = csilk_json_get_array(obj, "resourceTemplates");
        }
        size_t cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        snprintf(out, cap, "%zu template(s)", cnt);
    } else if (strcmp(nm, "read_mcp_resource") == 0) {
        const char* mime = csilk_json_get_string(obj, "mimeType");
        if (!mime || !mime[0]) {
            mime = csilk_json_get_string(obj, "mime_type");
        }
        if (mime && mime[0]) {
            snprintf(out, cap, "%s · %zu B", mime, strlen(result_json));
        } else {
            snprintf(out, cap, "%zu bytes", strlen(result_json));
        }
    } else if (strcmp(nm, "save_memory") == 0) {
        const char* mid = csilk_json_get_string(obj, "id");
        snprintf(out, cap, (mid && mid[0]) ? "saved %s" : "saved", mid ? mid : "");
    } else if (strcmp(nm, "list_memories") == 0) {
        csilk_json_t* arr = csilk_json_get_array(obj, "memories");
        size_t        cnt = (arr && csilk_json_is_array(arr)) ? csilk_json_array_size(arr) : 0;
        snprintf(out, cap, "%zu memory(ies)", cnt);
    } else if (strcmp(nm, "forget_memory") == 0) {
        const char* mid = csilk_json_get_string(obj, "id");
        snprintf(out, cap, (mid && mid[0]) ? "deleted %s" : "deleted", mid ? mid : "");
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
    } else if (explicit_fail) {
        const char* msg = csilk_json_get_string(obj, "message");
        if (!msg || !msg[0]) {
            msg = csilk_json_get_string(obj, "reason");
        }
        snprintf(out, cap, "%s", (msg && msg[0]) ? msg : "failed");
    } else {
        snprintf(out, cap, "%zu bytes", strlen(result_json));
    }

    if (explicit_fail && out_is_err) {
        *out_is_err = true;
    }

    csilk_json_free(obj);
}
