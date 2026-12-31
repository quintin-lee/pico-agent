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


const char*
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

void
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

void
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

void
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

void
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
    } else if (st->show_thinking || st->verbose) {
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

bool
cli_stderr_use_color(void)
{
    return isatty(STDERR_FILENO) && getenv("NO_COLOR") == NULL;
}

int64_t
cli_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void
cli_record_tool_timer(cli_stream_state_t* st, const char* id)
{
    if (!st || !id || !id[0]) {
        return;
    }
    int64_t now = cli_monotonic_ms();
    if (st->tool_timer_count < 16) {
        size_t idx = st->tool_timer_count++;
        snprintf(st->tool_timers[idx].id, sizeof(st->tool_timers[idx].id), "%s", id);
        st->tool_timers[idx].started_ms = now;
    } else {
        memmove(&st->tool_timers[0], &st->tool_timers[1], 15 * sizeof(st->tool_timers[0]));
        snprintf(st->tool_timers[15].id, sizeof(st->tool_timers[15].id), "%s", id);
        st->tool_timers[15].started_ms = now;
    }
}

void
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
    } else {
        cli_record_tool_timer(st, id);
        if (st->verbose) {
            char        summary[512];
            char        vbuf[96];
            const char* verb = pico_cli_tool_display_verb(name, vbuf, sizeof(vbuf));
            pico_cli_format_tool_call(name, args_json, summary, sizeof(summary));
            if (cli_stderr_use_color()) {
                fprintf(stderr,
                        "\n\x1b[33m●\x1b[0m \x1b[1m%s\x1b[0m%s%s\n",
                        verb,
                        summary[0] ? " " : "",
                        summary);
            } else {
                fprintf(stderr, "\n● %s%s%s\n", verb, summary[0] ? " " : "", summary);
            }
            fflush(stderr);
        }
    }
}

void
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

void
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
        bool use_color = cli_stderr_use_color();
        if (use_color) {
            fprintf(stderr, "  \x1b[2m⎿\x1b[0m  \x1b[1mDiff:\x1b[0m %s\n", path ? path : "");
        } else {
            fprintf(stderr, "  ⎿  Diff: %s\n", path ? path : "");
        }
        const char* p = diff_text;
        while (*p) {
            const char* nl = strchr(p, '\n');
            size_t      ll = nl ? (size_t)(nl - p) : strlen(p);
            if (use_color) {
                const char* col = "";
                if (ll >= 2 && p[0] == '@' && p[1] == '@') {
                    col = "\x1b[36m";
                } else if (ll >= 1 && p[0] == '+' && (ll < 3 || strncmp(p, "+++", 3) != 0)) {
                    col = "\x1b[32m";
                } else if (ll >= 1 && p[0] == '-' && (ll < 3 || strncmp(p, "---", 3) != 0)) {
                    col = "\x1b[31m";
                }
                if (col[0]) {
                    fprintf(stderr, "     %s%.*s\x1b[0m\n", col, (int)ll, p);
                } else {
                    fprintf(stderr, "     %.*s\n", (int)ll, p);
                }
            } else {
                fprintf(stderr, "     %.*s\n", (int)ll, p);
            }
            if (!nl) {
                break;
            }
            p = nl + 1;
        }
        fflush(stderr);
    }
}

void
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
