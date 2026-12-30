#include "services/ai/coding/tools/coding_tools_exec_ledger.h"

#include "services/ai/coding/context/coding_bg_proc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int64_t
ledger_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static bool
ledger_ctx_ready(const ai_tool_context_t* ctx, const char* proc_id)
{
    return ctx && ctx->task_session_id[0] && proc_id && proc_id[0];
}

void
coding_bg_ledger_report_start(const ai_tool_context_t* ctx,
                              const char*              proc_id,
                              const char*              kind,
                              const char*              command,
                              int64_t                  hard_limit_secs)
{
    if (!ledger_ctx_ready(ctx, proc_id)) {
        return;
    }
    char* path = coding_task_ledger_path(ctx->task_session_id);
    if (!path) {
        return;
    }
    coding_bg_proc_info_t info;
    bool                  have_info = (coding_bg_proc_get_info(proc_id, &info) == 0);
    coding_task_running_t task;
    memset(&task, 0, sizeof(task));
    coding_task_ledger_boot_id(task.daemon_boot_id, sizeof(task.daemon_boot_id));
    snprintf(task.task_id, sizeof(task.task_id), "%s", proc_id);
    snprintf(task.kind, sizeof(task.kind), "%s", (kind && kind[0]) ? kind : "background");
    const char* cmd = (have_info && info.command[0]) ? info.command : (command ? command : "");
    snprintf(task.command, sizeof(task.command), "%s", cmd);
    task.pid = have_info ? (int)info.pid : 0;
    task.started_at_ms = (have_info && info.started_at > 0)
                             ? (int64_t)info.started_at * 1000LL
                             : ledger_now_ms();
    task.hard_limit_secs = hard_limit_secs > 0 ? hard_limit_secs : 0;
    (void)coding_task_ledger_upsert_running_at(path, &task);
    free(path);
}

void
coding_bg_ledger_report_closed(const ai_tool_context_t*   ctx,
                               const char*                proc_id,
                               coding_task_close_reason_t reason,
                               bool                       has_exit_code,
                               int                        exit_code)
{
    if (!ledger_ctx_ready(ctx, proc_id)) {
        return;
    }
    char* path = coding_task_ledger_path(ctx->task_session_id);
    if (!path) {
        return;
    }
    coding_task_ledger_t* ledger = (coding_task_ledger_t*)calloc(1, sizeof(*ledger));
    if (!ledger) {
        (void)coding_task_ledger_remove_running_at(path, proc_id, NULL);
        free(path);
        return;
    }
    coding_task_closed_t rec;
    memset(&rec, 0, sizeof(rec));
    snprintf(rec.task_id, sizeof(rec.task_id), "%s", proc_id);
    rec.close_reason = reason;
    rec.has_exit_code = has_exit_code;
    rec.exit_code = exit_code;
    rec.closed_at_ms = ledger_now_ms();
    if (coding_task_ledger_read_at(path, ledger)) {
        for (size_t i = 0; i < ledger->running_count; i++) {
            if (strcmp(ledger->running[i].task_id, proc_id) != 0) {
                continue;
            }
            snprintf(rec.kind, sizeof(rec.kind), "%s", ledger->running[i].kind);
            snprintf(rec.command, sizeof(rec.command), "%s", ledger->running[i].command);
            if (ledger->running[i].started_at_ms > 0 &&
                rec.closed_at_ms >= ledger->running[i].started_at_ms) {
                rec.duration_secs =
                    (rec.closed_at_ms - ledger->running[i].started_at_ms) / 1000LL;
            }
            break;
        }
    }
    coding_task_ledger_free(ledger);
    free(ledger);
    (void)coding_task_ledger_record_closed_at(path, &rec);
    free(path);
}

void
coding_bg_ledger_report_end(const ai_tool_context_t* ctx, const char* proc_id)
{
    coding_bg_ledger_report_closed(ctx,
                                   proc_id,
                                   CODING_TASK_CLOSE_DETACHED_EXITED,
                                   false,
                                   0);
}
