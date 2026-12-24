#include "services/ai/coding/tools/coding_tools.h"
#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/ai_tools.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    bool               json_output;
    bool               codex_events;
    bool               verbose;
    bool               interactive_tty;
    bool               had_patch_success;
    const char*        workspace_root;
    pico_undo_stack_t* undo_stack;
    ai_runtime_stats_t last_stats;
    int                item_seq;
    char*              accumulated;
    size_t             acc_len;
    size_t             acc_cap;
    char*              thinking_acc;
    size_t             think_len;
    size_t             think_cap;
} cli_stream_state_t;

static volatile bool g_cli_in_turn = false;

static const char*
codex_item_type_for_tool(const char* tool_name)
{
    if (!tool_name) {
        return "tool_call";
    }
    if (coding_tool_is_shell_exec_family(tool_name) ||
        strcmp(tool_name, "run_checks") == 0) {
        return "command_execution";
    }
    if (strcmp(tool_name, "apply_patch") == 0) {
        return "file_change";
    }
    return "tool_call";
}

static void
emit_ndjson_event(const char* type, csilk_json_t* obj)
{
    csilk_json_add_string(obj, "type", type);
    size_t len = 0;
    char*  s = csilk_json_serialize(obj, &len);
    if (s) {
        fprintf(stdout, "%s\n", s);
        fflush(stdout);
        free(s);
    }
    csilk_json_free(obj);
}

static void
cli_acc_append(cli_stream_state_t* st, const char* chunk)
{
    if (!st || !chunk) {
        return;
    }
    size_t clen = strlen(chunk);
    if (st->acc_len + clen + 1 > st->acc_cap) {
        size_t ncap = st->acc_cap == 0 ? (clen + 1024) : (st->acc_cap * 2 + clen);
        char*  nb = (char*)realloc(st->accumulated, ncap);
        if (!nb) {
            return;
        }
        st->accumulated = nb;
        st->acc_cap = ncap;
    }
    memcpy(st->accumulated + st->acc_len, chunk, clen);
    st->acc_len += clen;
    st->accumulated[st->acc_len] = '\0';
}

static void
cli_on_text_chunk(const char* chunk, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    cli_acc_append(st, chunk);
    if (st->json_output) {
        if (st->codex_events) {
            return; /* Codex canonical events emit complete agent_message on turn end */
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "content", chunk ? chunk : "");
        emit_ndjson_event("delta", o);
    } else {
        fputs(chunk ? chunk : "", stdout);
        fflush(stdout);
    }
}

static void
cli_next_item_id(cli_stream_state_t* st, char* out, size_t cap)
{
    int seq = st ? st->item_seq++ : 0;
    snprintf(out, cap, "item_%d", seq);
}

static void
cli_think_append(cli_stream_state_t* st, const char* chunk)
{
    if (!st || !chunk) {
        return;
    }
    size_t clen = strlen(chunk);
    if (st->think_len + clen + 1 > st->think_cap) {
        size_t ncap = st->think_cap == 0 ? (clen + 1024) : (st->think_cap * 2 + clen);
        char*  nb = (char*)realloc(st->thinking_acc, ncap);
        if (!nb) {
            return;
        }
        st->thinking_acc = nb;
        st->think_cap = ncap;
    }
    memcpy(st->thinking_acc + st->think_len, chunk, clen);
    st->think_len += clen;
    st->thinking_acc[st->think_len] = '\0';
}

static void
cli_on_thinking_chunk(const char* chunk, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            cli_think_append(st, chunk);
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "content", chunk ? chunk : "");
        emit_ndjson_event("thinking", o);
    } else if (st->verbose) {
        fprintf(stderr, "%s", chunk ? chunk : "");
        fflush(stderr);
    }
}

static void
cli_add_codex_tool_started_fields(csilk_json_t* item, const char* name, const char* args_json)
{
    const char* itype = codex_item_type_for_tool(name);
    csilk_json_t* parsed = (args_json && args_json[0]) ? csilk_json_parse(args_json) : NULL;
    if (strcmp(itype, "command_execution") == 0) {
        const char* cmd = (parsed && csilk_json_is_object(parsed))
                              ? csilk_json_get_string(parsed, "command")
                              : NULL;
        csilk_json_add_string(item, "command", cmd ? cmd : "");
        csilk_json_add_string(item, "aggregated_output", "");
    } else if (strcmp(itype, "file_change") == 0) {
        csilk_json_t* changes = csilk_json_array();
        if (parsed && csilk_json_is_object(parsed)) {
            const char* path = csilk_json_get_string(parsed, "path");
            if (path && path[0]) {
                csilk_json_t* ch = csilk_json_object();
                csilk_json_add_string(ch, "path", path);
                const bool del = csilk_json_get_bool(parsed, "delete");
                csilk_json_add_string(ch, "kind", del ? "delete" : "update");
                csilk_json_array_append(changes, ch);
            }
        }
        csilk_json_add_object(item, "changes", changes);
    } else {
        csilk_json_add_string(item, "name", name ? name : "");
        csilk_json_add_string(item, "arguments", args_json ? args_json : "");
    }
    csilk_json_free(parsed);
}

static void
cli_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->undo_stack && st->workspace_root && name && strcmp(name, "apply_patch") == 0 &&
        args_json && args_json[0]) {
        pico_undo_snapshot_apply_patch_args(st->undo_stack, st->workspace_root, args_json);
    }

    if (st->json_output) {
        if (st->codex_events) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* item = csilk_json_object();
            char          item_id[64];
            if (id && id[0]) {
                snprintf(item_id, sizeof(item_id), "%s", id);
            } else {
                cli_next_item_id(st, item_id, sizeof(item_id));
            }
            csilk_json_add_string(item, "id", item_id);
            csilk_json_add_string(item, "type", codex_item_type_for_tool(name));
            cli_add_codex_tool_started_fields(item, name, args_json);
            csilk_json_add_string(item, "status", "in_progress");
            csilk_json_add_object(o, "item", item);
            emit_ndjson_event("item.started", o);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "id", id ? id : "");
            csilk_json_add_string(o, "name", name ? name : "");
            csilk_json_add_string(o, "arguments", args_json ? args_json : "");
            emit_ndjson_event("tool_call", o);
        }
    } else if (st->verbose) {
        char summary[512];
        pico_cli_format_tool_call(name, args_json, summary, sizeof(summary));
        fprintf(stderr, "\n[tool] %s %s\n", name ? name : "", summary);
        fflush(stderr);
    }
}

static void
cli_on_tool_output_chunk(const char* call_id, const char* stream, const char* chunk, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_add_string(o, "stream", stream ? stream : "stdout");
        csilk_json_add_string(o, "chunk", chunk ? chunk : "");
        emit_ndjson_event("tool_output", o);
    } else if (st->verbose && chunk && chunk[0]) {
        fputs(chunk, stderr);
        fflush(stderr);
    }
}

static void
cli_on_file_diff(const char* call_id, const char* path, const char* diff_text, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_add_string(o, "path", path ? path : "");
        csilk_json_add_string(o, "diff", diff_text ? diff_text : "");
        emit_ndjson_event("tool_diff", o);
    } else if (st->verbose && diff_text && diff_text[0]) {
        fprintf(stderr, "\n[diff %s]\n%s\n", path ? path : "", diff_text);
        fflush(stderr);
    }
}

static void
cli_on_plan_update(const char* call_id, const char* plan_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (!plan_json || !plan_json[0]) {
        return;
    }
    if (st->json_output) {
        if (st->codex_events) {
            csilk_json_t* parsed = csilk_json_parse(plan_json);
            csilk_json_t* items = csilk_json_array();
            if (parsed && csilk_json_is_object(parsed)) {
                const csilk_json_t* arr = csilk_json_get_array(parsed, "plan");
                if (arr) {
                    size_t n = csilk_json_array_size(arr);
                    for (size_t i = 0; i < n; i++) {
                        const csilk_json_t* it = csilk_json_array_get(arr, i);
                        const char* step = it ? csilk_json_get_string(it, "step") : "";
                        const char* status = it ? csilk_json_get_string(it, "status") : "";
                        csilk_json_t* ti = csilk_json_object();
                        csilk_json_add_string(ti, "text", step ? step : "");
                        csilk_json_add_bool(ti, "completed",
                                            status && strcmp(status, "completed") == 0);
                        csilk_json_array_append(items, ti);
                    }
                }
            }
            csilk_json_free(parsed);
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* item = csilk_json_object();
            char item_id[64];
            if (call_id && call_id[0]) {
                snprintf(item_id, sizeof(item_id), "%s", call_id);
            } else {
                cli_next_item_id(st, item_id, sizeof(item_id));
            }
            csilk_json_add_string(item, "id", item_id);
            csilk_json_add_string(item, "type", "todo_list");
            csilk_json_add_object(item, "items", items);
            csilk_json_add_object(o, "item", item);
            emit_ndjson_event("item.completed", o);
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "call_id", call_id ? call_id : "");
        csilk_json_t* parsed = csilk_json_parse(plan_json);
        if (parsed) {
            csilk_json_add_object(o, "plan", parsed);
        } else {
            csilk_json_add_string(o, "plan", plan_json);
        }
        emit_ndjson_event("plan_update", o);
    } else if (st->verbose) {
        csilk_json_t* parsed = csilk_json_parse(plan_json);
        if (parsed && csilk_json_is_object(parsed)) {
            const char*         expl = csilk_json_get_string(parsed, "explanation");
            const csilk_json_t* arr = csilk_json_get_array(parsed, "plan");
            fprintf(stderr, "\n[plan]%s%s\n", (expl && expl[0]) ? " " : "", expl ? expl : "");
            if (arr) {
                size_t n = csilk_json_array_size(arr);
                for (size_t i = 0; i < n; i++) {
                    const csilk_json_t* it = csilk_json_array_get(arr, i);
                    const char*         step = it ? csilk_json_get_string(it, "step") : "";
                    const char*         status = it ? csilk_json_get_string(it, "status") : "";
                    const char*         mark = (status && strcmp(status, "completed") == 0)
                                                   ? "[x]"
                                                   : ((status && strcmp(status, "in_progress") == 0)
                                                          ? "[~]"
                                                          : "[ ]");
                    fprintf(stderr, "  %s %s\n", mark, step ? step : "");
                }
            }
            fflush(stderr);
        }
        csilk_json_free(parsed);
    }
}

static void
cli_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    char                summary[256];
    bool                is_err = false;
    pico_cli_format_tool_result(name, result_json, summary, sizeof(summary), &is_err);
    if (name && strcmp(name, "apply_patch") == 0 && !is_err) {
        st->had_patch_success = true;
    }
    if (st->json_output) {
        if (st->codex_events) {
            const char*   itype = codex_item_type_for_tool(name);
            csilk_json_t* parsed = (result_json && result_json[0]) ? csilk_json_parse(result_json) : NULL;
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* item = csilk_json_object();
            char          item_id[64];
            if (id && id[0]) {
                snprintf(item_id, sizeof(item_id), "%s", id);
            } else {
                cli_next_item_id(st, item_id, sizeof(item_id));
            }
            csilk_json_add_string(item, "id", item_id);
            csilk_json_add_string(item, "type", itype);
            if (strcmp(itype, "command_execution") == 0) {
                const char* cmd = (parsed && csilk_json_is_object(parsed))
                                      ? csilk_json_get_string(parsed, "command")
                                      : NULL;
                const char* out_s = NULL;
                if (parsed && csilk_json_is_object(parsed)) {
                    out_s = csilk_json_get_string(parsed, "stdout");
                    if (!out_s || !out_s[0]) {
                        out_s = csilk_json_get_string(parsed, "output");
                    }
                    if (!out_s || !out_s[0]) {
                        out_s = csilk_json_get_string(parsed, "stderr");
                    }
                }
                int exit_code = is_err ? 1 : 0;
                if (parsed && csilk_json_is_object(parsed) &&
                    csilk_json_get(parsed, "exit_code") != NULL) {
                    exit_code = (int)csilk_json_get_number(parsed, "exit_code");
                }
                csilk_json_add_string(item, "command", cmd ? cmd : "");
                csilk_json_add_string(item, "aggregated_output", out_s ? out_s : summary);
                csilk_json_add_number(item, "exit_code", (double)exit_code);
            } else if (strcmp(itype, "file_change") == 0) {
                csilk_json_t* changes = csilk_json_array();
                if (parsed && csilk_json_is_object(parsed)) {
                    const csilk_json_t* files = csilk_json_get_array(parsed, "files");
                    if (files) {
                        size_t nf = csilk_json_array_size(files);
                        for (size_t i = 0; i < nf; i++) {
                            const csilk_json_t* f = csilk_json_array_get(files, i);
                            if (!f) {
                                continue;
                            }
                            csilk_json_t* ch = csilk_json_object();
                            const char* fp = csilk_json_get_string(f, "path");
                            const char* fk = csilk_json_get_string(f, "action");
                            if (!fk || !fk[0]) {
                                fk = csilk_json_get_string(f, "kind");
                            }
                            csilk_json_add_string(ch, "path", fp ? fp : "");
                            csilk_json_add_string(ch, "kind", fk && fk[0] ? fk : "update");
                            csilk_json_array_append(changes, ch);
                        }
                    } else {
                        const char* fp = csilk_json_get_string(parsed, "path");
                        if (fp && fp[0]) {
                            csilk_json_t* ch = csilk_json_object();
                            csilk_json_add_string(ch, "path", fp);
                            bool del = csilk_json_get_bool(parsed, "deleted");
                            bool cre = csilk_json_get_bool(parsed, "created");
                            csilk_json_add_string(ch, "kind", del ? "delete" : (cre ? "add" : "update"));
                            csilk_json_array_append(changes, ch);
                        }
                    }
                }
                csilk_json_add_object(item, "changes", changes);
            } else {
                csilk_json_add_string(item, "name", name ? name : "");
                csilk_json_add_string(item, "output", summary);
            }
            csilk_json_add_string(item, "status", is_err ? "failed" : "completed");
            csilk_json_add_object(o, "item", item);
            emit_ndjson_event("item.completed", o);
            csilk_json_free(parsed);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "id", id ? id : "");
            csilk_json_add_string(o, "name", name ? name : "");
            csilk_json_add_string(o, "result", result_json ? result_json : "");
            emit_ndjson_event("tool_result", o);
        }
    } else if (is_err || st->verbose) {
        fprintf(stderr,
                "[%s] %s: %s\n",
                is_err ? "fail" : "done",
                name ? name : "",
                summary);
        fflush(stderr);
    }
}

static int
cli_on_approval_request(const ai_approval_request_t* req,
                        ai_approval_decision_t*      out_decision,
                        char*                        out_feedback,
                        size_t                       feedback_cap,
                        void*                        udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (!st->interactive_tty) {
        *out_decision = AI_APPROVAL_DENY;
        if (out_feedback && feedback_cap > 0) {
            snprintf(out_feedback,
                     feedback_cap,
                     "No interactive TTY available; re-run with --approval never to auto-approve.");
        }
        return 0;
    }

    FILE* tty_in = fopen("/dev/tty", "r");
    FILE* tty_out = fopen("/dev/tty", "w");
    if (!tty_in || !tty_out) {
        if (tty_in) {
            fclose(tty_in);
        }
        if (tty_out) {
            fclose(tty_out);
        }
        *out_decision = AI_APPROVAL_DENY;
        return 0;
    }

    fprintf(tty_out, "\n[APPROVAL REQUIRED] %s\n", req->summary);
    fprintf(tty_out, "  reason: %s\n", req->reason);
    if (req->command[0]) {
        fprintf(tty_out, "  command: %s\n", req->command);
    }
    if (req->path[0]) {
        fprintf(tty_out, "  path: %s\n", req->path);
    }
    if (req->diff_preview[0]) {
        fprintf(tty_out, "  preview:\n%s\n", req->diff_preview);
    }
    fprintf(tty_out, "Allow? [a] once / [s] session / [d] deny: ");
    fflush(tty_out);

    char line[512] = {0};
    if (!fgets(line, sizeof(line), tty_in)) {
        *out_decision = AI_APPROVAL_DENY;
    } else if (line[0] == 'a' || line[0] == 'A' || line[0] == 'y' || line[0] == 'Y') {
        *out_decision = AI_APPROVAL_ALLOW_ONCE;
    } else if (line[0] == 's' || line[0] == 'S') {
        *out_decision = AI_APPROVAL_ALLOW_SESSION;
    } else {
        *out_decision = AI_APPROVAL_DENY;
        if (out_feedback && feedback_cap > 0) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }
            if (len > 1 && (line[0] == 'd' || line[0] == 'D') && line[1] == ' ') {
                snprintf(out_feedback, feedback_cap, "%s", line + 2);
            } else {
                snprintf(out_feedback, feedback_cap, "Denied by user");
            }
        }
    }
    fclose(tty_in);
    fclose(tty_out);
    return 0;
}

static void
cli_on_compact(const char* trigger,
               const char* strategy,
               size_t      messages_compacted,
               size_t      tokens_before,
               size_t      tokens_after,
               const char* summary,
               void*       udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "trigger", trigger ? trigger : "mid_turn");
        csilk_json_add_string(o, "strategy", strategy ? strategy : "heuristic");
        csilk_json_add_number(o, "messages_compacted", (double)messages_compacted);
        csilk_json_add_number(o, "tokens_before", (double)tokens_before);
        csilk_json_add_number(o, "tokens_after", (double)tokens_after);
        if (summary && summary[0]) {
            csilk_json_add_string(o, "summary", summary);
        }
        emit_ndjson_event("session.compacted", o);
    } else if (st->verbose) {
        fprintf(stderr,
                "\n[compact:%s/%s] %zu %s (~%zu -> ~%zu est. tokens)\n",
                (trigger && trigger[0]) ? trigger : "mid_turn",
                (strategy && strategy[0]) ? strategy : "heuristic",
                messages_compacted,
                (strategy && strcmp(strategy, "micro") == 0) ? "tool output(s) pruned" : "message(s) compacted",
                tokens_before,
                tokens_after);
        fflush(stderr);
    }
}

static void
cli_on_retry(int attempt, int max_retries, int delay_ms, const char* reason, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (st->json_output) {
        if (st->codex_events) {
            return;
        }
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_number(o, "attempt", (double)attempt);
        csilk_json_add_number(o, "max_retries", (double)max_retries);
        csilk_json_add_number(o, "delay_ms", (double)delay_ms);
        csilk_json_add_string(o, "reason", reason ? reason : "");
        emit_ndjson_event("turn.retry", o);
    } else if (st->verbose) {
        fprintf(stderr,
                "\n[retry %d/%d] waiting %.1fs: %s\n",
                attempt,
                max_retries,
                (double)delay_ms / 1000.0,
                (reason && reason[0]) ? reason : "transient error");
        fflush(stderr);
    }
}

static void
cli_on_error(const ai_runtime_status_t* status, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    const char* msg = (status && status->detail[0])
                          ? status->detail
                          : ((status && status->message[0]) ? status->message : "error");
    if (st->json_output) {
        if (st->codex_events) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* err = csilk_json_object();
            csilk_json_add_string(err, "message", msg);
            csilk_json_add_object(o, "error", err);
            emit_ndjson_event("turn.failed", o);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_number(o, "code", status ? (double)status->code : -1);
            csilk_json_add_string(o, "message", msg);
            emit_ndjson_event("error", o);
        }
    } else {
        fprintf(stderr, "\n[error] %s\n", msg);
        fflush(stderr);
    }
}

static void
cli_on_done(const ai_runtime_stats_t* stats, void* udata)
{
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (stats) {
        st->last_stats = *stats;
    }
    if (st->json_output) {
        if (st->codex_events) {
            if (st->thinking_acc && st->thinking_acc[0]) {
                csilk_json_t* ro = csilk_json_object();
                csilk_json_t* ritem = csilk_json_object();
                char          rid[64];
                cli_next_item_id(st, rid, sizeof(rid));
                csilk_json_add_string(ritem, "id", rid);
                csilk_json_add_string(ritem, "type", "reasoning");
                csilk_json_add_string(ritem, "text", st->thinking_acc);
                csilk_json_add_object(ro, "item", ritem);
                emit_ndjson_event("item.completed", ro);
            }
            if (st->accumulated && st->accumulated[0]) {
                csilk_json_t* mo = csilk_json_object();
                csilk_json_t* item = csilk_json_object();
                char          mid[64];
                cli_next_item_id(st, mid, sizeof(mid));
                csilk_json_add_string(item, "id", mid);
                csilk_json_add_string(item, "type", "agent_message");
                csilk_json_add_string(item, "text", st->accumulated);
                csilk_json_add_object(mo, "item", item);
                emit_ndjson_event("item.completed", mo);
            }
            csilk_json_t* o = csilk_json_object();
            csilk_json_t* usage = csilk_json_object();
            csilk_json_add_number(usage, "input_tokens", stats ? (double)stats->prompt_tokens : 0);
            csilk_json_add_number(usage, "cached_input_tokens", stats ? (double)stats->cached_tokens : 0);
            csilk_json_add_number(usage, "output_tokens", stats ? (double)stats->completion_tokens : 0);
            csilk_json_add_number(usage, "reasoning_output_tokens", stats ? (double)stats->reasoning_tokens : 0);
            csilk_json_add_number(usage, "total_tokens", stats ? (double)stats->total_tokens : 0);
            csilk_json_add_object(o, "usage", usage);
            emit_ndjson_event("turn.completed", o);
        } else {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "finish_reason", stats ? stats->finish_reason : "stop");
            csilk_json_add_number(o, "iterations", stats ? (double)stats->iterations_done : 0);
            csilk_json_add_number(o, "tool_calls", stats ? (double)stats->tool_calls_count : 0);
            csilk_json_add_number(o, "total_tokens", stats ? (double)stats->total_tokens : 0);
            csilk_json_add_number(o, "prompt_tokens", stats ? (double)stats->prompt_tokens : 0);
            csilk_json_add_number(o, "cached_tokens", stats ? (double)stats->cached_tokens : 0);
            csilk_json_add_number(o, "completion_tokens", stats ? (double)stats->completion_tokens : 0);
            csilk_json_add_number(o, "reasoning_tokens", stats ? (double)stats->reasoning_tokens : 0);
            csilk_json_add_number(o, "last_prompt_tokens", stats ? (double)stats->last_prompt_tokens : 0);
            if (stats && stats->last_response_id[0]) {
                csilk_json_add_string(o, "response_id", stats->last_response_id);
            }
            csilk_json_add_number(o, "cost_usd", stats ? stats->total_cost : 0.0);
            csilk_json_add_number(o, "elapsed_ms", stats ? (double)stats->elapsed_ms : 0);
            emit_ndjson_event("done", o);
        }
    } else {
        fprintf(stdout, "\n");
        fflush(stdout);
    }
}

int
coding_cli_run_single_turn(const char*                  workspace_root,
                const char* const*           extra_writable_dirs,
                size_t                       extra_writable_dir_count,
                ai_sandbox_mode_t            sandbox,
                ai_approval_policy_t         approval,
                const char*                  provider,
                const char*                  model,
                const char*                  reasoning_effort,
                int                          max_turns,
                bool                         enable_thinking,
                bool                         enable_web_search,
                const char* const*           image_paths,
                size_t                       image_count,
                bool                         json_output,
                ai_approval_session_cache_t* approval_cache,
                pico_undo_stack_t*           undo_stack,
                csilk_json_t**               history_ptr,
                const char*                  prompt,
                bool                         interactive_tty,
                ai_runtime_stats_t*          out_stats,
                char**                       out_last_message)
{
    if (out_last_message) {
        *out_last_message = NULL;
    }
    csilk_json_t* history = *history_ptr;
    char          pr_name[128] = {0};
    char          pr_err[256] = {0};
    char*         pr_expanded = coding_prompts_expand(
        workspace_root, prompt, pr_name, sizeof(pr_name), pr_err, sizeof(pr_err));
    if (pr_err[0]) {
        fprintf(stderr, "Error: %s\n", pr_err);
        return 1;
    }
    const char* eff_prompt = pr_expanded ? pr_expanded : prompt;
    if (pr_name[0] && !json_output) {
        fprintf(stderr, "[prompt] /prompts:%s\n", pr_name);
        fflush(stderr);
    }
    char  attached[512] = {0};
    char* expanded_prompt =
        pico_cli_expand_at_mentions(workspace_root, eff_prompt, attached, sizeof(attached));
    free(pr_expanded);
    if (!expanded_prompt) {
        expanded_prompt = strdup(prompt);
    }
    char  sk_attached[256] = {0};
    char* expanded_sk = coding_skills_expand_dollar_mentions(
        workspace_root, expanded_prompt, sk_attached, sizeof(sk_attached));
    if (expanded_sk) {
        free(expanded_prompt);
        expanded_prompt = expanded_sk;
    }
    if (image_paths && image_count > 0) {
        char        resolved_imgs[AI_VISION_MAX_IMAGES][PATH_MAX];
        const char* img_ptrs[AI_VISION_MAX_IMAGES];
        size_t      ok_cnt = 0;
        for (size_t i = 0; i < image_count && i < AI_VISION_MAX_IMAGES; i++) {
            char ierr[256] = {0};
            if (coding_resolve_path_ex(workspace_root,
                                       extra_writable_dirs,
                                       extra_writable_dir_count,
                                       image_paths[i],
                                       false,
                                       true,
                                       false,
                                       resolved_imgs[ok_cnt],
                                       PATH_MAX,
                                       ierr,
                                       sizeof(ierr)) != 0) {
                fprintf(stderr, "Error: image path invalid (%s): %s\n", image_paths[i], ierr);
                free(expanded_prompt);
                return 1;
            }
            img_ptrs[ok_cnt] = resolved_imgs[ok_cnt];
            ok_cnt++;
        }
        char* img_analysis = NULL;
        char  verr[256] = {0};
        if (coding_image_analyze_files(img_ptrs,
                                       ok_cnt,
                                       "Describe these image(s) carefully for a software engineering task, transcribing relevant text, errors, and UI layout.",
                                       provider,
                                       model,
                                       &img_analysis,
                                       verr,
                                       sizeof(verr)) != 0) {
            fprintf(stderr, "Error: failed to analyze image(s): %s\n", verr[0] ? verr : "vision error");
            free(img_analysis);
            free(expanded_prompt);
            return 1;
        }
        if (img_analysis && img_analysis[0]) {
            size_t need = strlen(img_analysis) + strlen(expanded_prompt) + 64;
            char*  with_img = (char*)malloc(need);
            if (with_img) {
                snprintf(with_img,
                         need,
                         "[ATTACHED IMAGES ANALYSIS]\n%s\n\n%s",
                         img_analysis,
                         expanded_prompt);
                free(expanded_prompt);
                expanded_prompt = with_img;
            }
        }
        free(img_analysis);
    }
    if (attached[0] && !json_output) {
        fprintf(stderr, "[context] attached: %s\n", attached);
        fflush(stderr);
    }
    if (sk_attached[0] && !json_output) {
        fprintf(stderr, "[skill] invoked: %s\n", sk_attached);
        fflush(stderr);
    }

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.session_id = 0;
    rctx.enable_coding_tools = true;
    rctx.enable_web_search = enable_web_search;
    {
        pico_coding_config_t scfg;
        pico_coding_config_load(workspace_root, NULL, &scfg);
        rctx.context_window = coding_compact_resolve_context_window_for_model(
            scfg.context_window, (model && model[0]) ? model : scfg.model);
        rctx.auto_compact_pct = scfg.auto_compact_pct;
        if (g_cli_thread_id[0]) {
            snprintf(rctx.compact_session_id, sizeof(rctx.compact_session_id), "%s", g_cli_thread_id);
        }
        if (scfg.has_subagents_enabled && !scfg.subagents_enabled) {
            snprintf(rctx.disallowed_tools,
                     sizeof(rctx.disallowed_tools),
                     "delegate_task,spawn_agent,send_to_agent,send_input,wait_agent,wait,list_agents,close_agent,resume_agent,spawn_agents_on_csv");
        }
        if (scfg.has_memories_enabled && !scfg.memories_enabled) {
            size_t dl = strlen(rctx.disallowed_tools);
            snprintf(rctx.disallowed_tools + dl,
                     sizeof(rctx.disallowed_tools) - dl,
                     "%ssave_memory,list_memories,forget_memory",
                     dl > 0 ? "," : "");
        }
        if (scfg.has_subagent_auto_mode) {
            snprintf(rctx.subagent_auto_mode,
                     sizeof(rctx.subagent_auto_mode),
                     "%s",
                     scfg.subagent_auto_mode);
        }
    }
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", workspace_root);
    for (size_t ei = 0;
         ei < extra_writable_dir_count && ei < AI_MAX_EXTRA_WRITABLE_DIRS;
         ei++) {
        if (extra_writable_dirs && extra_writable_dirs[ei] && extra_writable_dirs[ei][0]) {
            snprintf(rctx.extra_writable_dirs[rctx.extra_writable_dir_count++],
                     sizeof(rctx.extra_writable_dirs[0]),
                     "%s",
                     extra_writable_dirs[ei]);
        }
    }
    rctx.sandbox_mode = sandbox;
    rctx.approval_policy = approval;
    rctx.approval_cache = approval_cache;
    rctx.limits.max_iterations = max_turns;
    rctx.limits.token_budget = 0;
    rctx.limits.tool_budget = max_turns * 6 > 120 ? max_turns * 6 : 120;
    rctx.cancel_token = &g_cli_cancel;
    if (provider && provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", provider);
    }
    if (model && model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", model);
    }
    if (reasoning_effort && reasoning_effort[0] && strcmp(reasoning_effort, "auto") != 0) {
        snprintf(rctx.reasoning_effort, sizeof(rctx.reasoning_effort), "%s", reasoning_effort);
    }
    coding_context_get_verbosity(rctx.model_verbosity, sizeof(rctx.model_verbosity));
    coding_context_get_model_wire_opts(rctx.service_tier,
                                       sizeof(rctx.service_tier),
                                       rctx.reasoning_summary,
                                       sizeof(rctx.reasoning_summary));
    if (enable_thinking) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }

    if (undo_stack) {
        pico_undo_begin_turn_git(
            undo_stack, csilk_json_array_size(history), prompt, workspace_root);
    }

    csilk_json_t* user_msg = csilk_json_object();
    csilk_json_add_string(user_msg, "role", "user");
    csilk_json_add_string(user_msg, "content", expanded_prompt ? expanded_prompt : prompt);
    csilk_json_array_append(history, user_msg);
    free(expanded_prompt);

    csilk_json_free(rctx.messages);
    rctx.messages = csilk_json_copy(history);

    cli_stream_state_t st = {
        .json_output = json_output,
        .codex_events = json_output && g_cli_codex_events,
        .verbose = g_cli_verbose,
        .interactive_tty = interactive_tty,
        .had_patch_success = false,
        .workspace_root = workspace_root,
        .undo_stack = undo_stack,
        .accumulated = NULL,
        .acc_len = 0,
        .acc_cap = 0,
    };
    memset(&st.last_stats, 0, sizeof(st.last_stats));
    if (st.codex_events) {
        csilk_json_t* th = csilk_json_object();
        csilk_json_add_string(th, "thread_id", g_cli_thread_id[0] ? g_cli_thread_id : "ephemeral");
        emit_ndjson_event("thread.started", th);
        emit_ndjson_event("turn.started", csilk_json_object());
    }

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = cli_on_text_chunk,
        .on_thinking_chunk = cli_on_thinking_chunk,
        .on_tool_call = cli_on_tool_call,
        .on_tool_result = cli_on_tool_result,
        .on_error = cli_on_error,
        .on_retry = cli_on_retry,
        .on_done = cli_on_done,
        .on_tool_output_chunk = cli_on_tool_output_chunk,
        .on_approval_request = cli_on_approval_request,
        .on_file_diff = cli_on_file_diff,
        .on_plan_update = cli_on_plan_update,
        .on_compact = cli_on_compact,
    };

    g_cli_cancel = false;
    g_cli_in_turn = true;
    ai_runtime_status_t status = ai_runtime_execute_stream(NULL, &rctx, &cbs, &st);
    g_cli_in_turn = false;

    if (undo_stack) {
        if (st.had_patch_success) {
            pico_undo_mark_mutation(undo_stack);
        }
        pico_undo_commit_turn(undo_stack);
    }

    if (st.accumulated && st.accumulated[0]) {
        csilk_json_t* asst_msg = csilk_json_object();
        csilk_json_add_string(asst_msg, "role", "assistant");
        csilk_json_add_string(asst_msg, "content", st.accumulated);
        csilk_json_array_append(history, asst_msg);
        if (out_last_message) {
            *out_last_message = strdup(st.accumulated);
        }
    } else if (status.code != AI_RUNTIME_ERR_OK) {
        coding_cli_pop_trailing_user_msg(history_ptr);
    }

    if (out_stats) {
        *out_stats = rctx.stats;
    }

    free(st.accumulated);
    free(st.thinking_acc);
    ai_runtime_context_free(&rctx);
    return (status.code == AI_RUNTIME_ERR_OK) ? 0 : 1;
}
