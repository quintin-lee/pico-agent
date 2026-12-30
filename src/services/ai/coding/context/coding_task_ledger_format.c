#include "services/ai/coding/context/coding_task_ledger_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char*
closed_status_text(const coding_task_closed_t* rec)
{
    switch (rec->close_reason) {
    case CODING_TASK_CLOSE_DAEMON_RESTARTED:
        return "Interrupted by Daemon restart";
    case CODING_TASK_CLOSE_USER_STOP_TURN:
    case CODING_TASK_CLOSE_KILLED:
        return "Terminated by user stop";
    case CODING_TASK_CLOSE_CLIENT_DISCONNECTED:
        return "Stopped after client disconnected";
    case CODING_TASK_CLOSE_HARD_TIMEOUT:
        return "Reached hard timeout while turn was idle";
    case CODING_TASK_CLOSE_DETACHED_EXITED:
        if (rec->has_exit_code && rec->exit_code == 0) {
            return "Completed while turn was idle (Exit Code 0)";
        }
        return "Failed while turn was idle";
    case CODING_TASK_CLOSE_AGENT_STOPPED:
    default:
        return "Failed while turn was idle";
    }
}

char*
coding_task_ledger_format_closed(const coding_task_closed_t* records,
                                 size_t                      count,
                                 uint32_t                    dropped_count)
{
    size_t visible = 0;
    for (size_t i = 0; i < count; i++) {
        if (records[i].close_reason != CODING_TASK_CLOSE_AGENT_STOPPED) {
            visible++;
        }
    }
    if (visible == 0 && dropped_count == 0) {
        return NULL;
    }

    size_t cap = 512 + count * 1024;
    char*  out = (char*)calloc(1, cap);
    if (!out) {
        return NULL;
    }
    size_t len = 0;
#define APPEND(...)                                                                          \
    do {                                                                                     \
        if (len < cap) {                                                                     \
            int _n = snprintf(out + len, cap - len, __VA_ARGS__);                            \
            if (_n > 0) {                                                                    \
                len += (size_t)_n;                                                           \
                if (len >= cap) {                                                            \
                    len = cap - 1;                                                           \
                }                                                                            \
            }                                                                                \
        }                                                                                    \
    } while (0)

    if (visible > 0) {
        APPEND("[Background task closure notice]\n");
    }
    for (size_t i = 0; i < count; i++) {
        const coding_task_closed_t* r = &records[i];
        if (r->close_reason == CODING_TASK_CLOSE_AGENT_STOPPED) {
            continue;
        }
        APPEND("- task %s: %s (duration %llds", r->task_id, closed_status_text(r),
               (long long)r->duration_secs);
        if (r->has_exit_code) {
            APPEND(", exit code %d", r->exit_code);
        }
        if (!coding_task_ledger_is_blank_or_dash(r->log_path)) {
            APPEND(", log: %s", r->log_path);
        }
        APPEND(")\n");
        if (r->incremental_tail[0]) {
            const char* p = r->incremental_tail;
            int         lines = 0;
            while (*p && lines < 12) {
                const char* nl = strchr(p, '\n');
                size_t      ll = nl ? (size_t)(nl - p) : strlen(p);
                APPEND("  tail: %.*s\n", (int)ll, p);
                lines++;
                if (!nl) {
                    break;
                }
                p = nl + 1;
            }
        }
    }
    if (dropped_count > 0) {
        APPEND("(%u earlier closures dropped)\n", dropped_count);
    }
#undef APPEND
    return out;
}

char*
coding_task_ledger_reconcile_and_format(const char* session_id,
                                        const char* current_boot_id,
                                        int64_t     now_ms)
{
    if (!session_id || !session_id[0] || !current_boot_id || !current_boot_id[0]) {
        return NULL;
    }
    char* path = coding_task_ledger_path(session_id);
    if (!path) {
        return NULL;
    }
    if (coding_task_ledger_reconcile_restart_at(path, current_boot_id, now_ms, NULL) != 0) {
        free(path);
        return NULL;
    }
    coding_task_closed_t records[CODING_TASK_LEDGER_MAX_PENDING];
    size_t               count = 0;
    uint32_t             dropped = 0;
    if (!coding_task_ledger_take_pending_at(path, records, CODING_TASK_LEDGER_MAX_PENDING,
                                            &count, &dropped)) {
        free(path);
        return NULL;
    }
    free(path);
    return coding_task_ledger_format_closed(records, count, dropped);
}
