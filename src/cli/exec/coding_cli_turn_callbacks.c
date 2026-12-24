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

void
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
        int64_t elapsed_ms = -1;
        if (id && id[0]) {
            for (size_t i = st->tool_timer_count; i > 0; i--) {
                size_t idx = i - 1;
                if (strcmp(st->tool_timers[idx].id, id) == 0) {
                    elapsed_ms = cli_monotonic_ms() - st->tool_timers[idx].started_ms;
                    if (elapsed_ms < 0) {
                        elapsed_ms = 0;
                    }
                    if (idx + 1 < st->tool_timer_count) {
                        memmove(&st->tool_timers[idx],
                                &st->tool_timers[idx + 1],
                                (st->tool_timer_count - idx - 1) * sizeof(st->tool_timers[0]));
                    }
                    st->tool_timer_count--;
                    break;
                }
            }
        }
        char dur_raw[28] = {0};
        char dur_buf[36] = {0};
        if (elapsed_ms >= 0) {
            pico_cli_format_duration_ms(elapsed_ms, dur_raw, sizeof(dur_raw));
            if (dur_raw[0]) {
                snprintf(dur_buf, sizeof(dur_buf), " (%s)", dur_raw);
            }
        }
        char        vbuf[96];
        const char* verb = pico_cli_tool_display_verb(name, vbuf, sizeof(vbuf));
        bool        use_color = cli_stderr_use_color();
        if (is_err) {
            if (use_color) {
                fprintf(stderr,
                        "  \x1b[2m⎿\x1b[0m  \x1b[31m✗ %s: %s\x1b[0m\x1b[2m%s\x1b[0m\n",
                        verb,
                        summary,
                        dur_buf);
            } else {
                fprintf(stderr, "  ⎿  ✗ %s: %s%s\n", verb, summary, dur_buf);
            }
        } else if (use_color) {
            fprintf(stderr,
                    "  \x1b[2m⎿\x1b[0m  \x1b[32m✓\x1b[0m %s\x1b[2m%s\x1b[0m\n",
                    summary,
                    dur_buf);
        } else {
            fprintf(stderr, "  ⎿  ✓ %s%s\n", summary, dur_buf);
        }
        fflush(stderr);
    }
}

int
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

void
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

void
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

void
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

void
cli_on_segment(int                       segment_completed,
               int                       max_segments,
               int                       segment_iterations,
               int                       total_iterations,
               const ai_runtime_stats_t* stats,
               void*                     udata)
{
    (void)stats;
    cli_stream_state_t* st = (cli_stream_state_t*)udata;
    if (!st || st->codex_events) {
        return;
    }
    if (st->json_output) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_int(o, "segment", segment_completed);
        csilk_json_add_int(o, "max_segments", max_segments);
        csilk_json_add_int(o, "next_segment", segment_completed + 1);
        csilk_json_add_int(o, "segment_iterations", segment_iterations);
        csilk_json_add_int(o, "total_iterations", total_iterations);
        emit_ndjson_event("turn.segment", o);
    } else {
        fprintf(stderr,
                "[segment %d/%d] checkpoint saved — continuing...\n",
                segment_completed,
                max_segments);
        fflush(stderr);
    }
}

void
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
            csilk_json_add_int(o, "segments_used", stats ? stats->segments_used : 0);
            csilk_json_add_int(o, "max_segments", st->max_segments);
            csilk_json_add_string(o, "budget_reason", stats ? stats->budget_reason : "");
            emit_ndjson_event("done", o);
        }
    } else {
        fprintf(stdout, "\n");
        fflush(stdout);
    }
}
