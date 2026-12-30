#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file coding_task_ledger.h
 * @brief Session-scoped durable ledger for background tasks
 *        (`<session_id>.tasks.json`).
 *
 * Tracks running background tasks with their daemon boot id and reconciles
 * tasks left over from previous boots into pending closures that can be
 * surfaced to the model as deterministic "interrupted by daemon restart"
 * notices. All mutations are atomic (temp file + fsync + rename) and
 * serialized by a ledger write lock.
 */

#define CODING_TASK_LEDGER_TAIL_BYTES     2048
#define CODING_TASK_LEDGER_MAX_PENDING    16
#define CODING_TASK_LEDGER_MAX_LOGS       64
#define CODING_TASK_LEDGER_BOOT_ID_CAP    64

typedef enum {
    CODING_TASK_CLOSE_USER_STOP_TURN = 0,
    CODING_TASK_CLOSE_CLIENT_DISCONNECTED,
    CODING_TASK_CLOSE_DETACHED_EXITED,
    CODING_TASK_CLOSE_HARD_TIMEOUT,
    CODING_TASK_CLOSE_KILLED,
    CODING_TASK_CLOSE_AGENT_STOPPED,
    CODING_TASK_CLOSE_DAEMON_RESTARTED,
} coding_task_close_reason_t;

typedef struct {
    char    daemon_boot_id[CODING_TASK_LEDGER_BOOT_ID_CAP];
    char    task_id[64];
    char    kind[32];
    char    command[512];
    int     pid;
    char    log_path[512];
    int64_t started_at_ms;
    int64_t hard_limit_secs;
} coding_task_running_t;

typedef struct {
    char                       task_id[64];
    char                       kind[32];
    char                       command[512];
    coding_task_close_reason_t close_reason;
    int64_t                    duration_secs;
    char                       log_path[512];
    char                       incremental_tail[CODING_TASK_LEDGER_TAIL_BYTES + 1];
    bool                       has_exit_code;
    int                        exit_code;
    int64_t                    closed_at_ms;
} coding_task_closed_t;

typedef struct {
    char task_id[64];
    char log_path[512];
} coding_task_log_ref_t;

typedef struct {
    coding_task_running_t* running;
    size_t                 running_count;
    coding_task_closed_t*  pending;
    size_t                 pending_count;
    uint32_t               dropped_closure_count;
    coding_task_log_ref_t* task_logs;
    size_t                 task_log_count;
} coding_task_ledger_t;

const char* coding_task_close_reason_name(coding_task_close_reason_t reason);
coding_task_close_reason_t coding_task_close_reason_parse(const char* name);

/** Resolve `<session_dir>/<session_id>.tasks.json` (caller frees), or NULL
 *  when session_id is not a safe session identifier. */
char* coding_task_ledger_path(const char* session_id);

/** Session-directory-aware purge of `<session_id>.tasks.json`. */
void coding_task_ledger_purge_session(const char* session_id);

/** Default daemon boot id: `PICO_AGENT_BOOT_ID` or `pid-<pid>`. */
void coding_task_ledger_boot_id(char* out, size_t cap);

/** UTF-8 safe suffix truncation to at most max_bytes (caller frees). */
char* coding_task_ledger_truncate_tail_utf8(const char* raw, size_t max_bytes);

/** Read the bounded log tail (missing/empty/"-" returns an empty string). */
char* coding_task_ledger_read_log_tail_bounded(const char* log_path, size_t max_bytes);

void coding_task_ledger_free(coding_task_ledger_t* ledger);

/* Missing file -> empty ledger (true). Corrupt JSON -> false (out untouched). */
bool coding_task_ledger_read_at(const char* path, coding_task_ledger_t* out);

/* Internal atomic serializer (coding_task_ledger.c). */
bool coding_task_ledger_write_atomic(const char* path, const coding_task_ledger_t* ledger);

/* Atomic, lock-protected read-modify-write operations. All return true on I/O
 * success. */
bool coding_task_ledger_upsert_running_at(const char*                    path,
                                          const coding_task_running_t*   task);
bool coding_task_ledger_remove_running_at(const char* path, const char* task_id, bool* out_removed);
bool coding_task_ledger_record_closed_at(const char*                  path,
                                         const coding_task_closed_t*  record);

/** Reconcile stale-boot running tasks into pending closures. Returns 0 on
 *  success, -1 on I/O/parse failure. `out_moved` may be NULL. */
int coding_task_ledger_reconcile_restart_at(const char*    path,
                                            const char*    current_boot_id,
                                            int64_t        now_ms,
                                            size_t*        out_moved);

/** Atomically drain pending closures. Returns true on success; out_count may
 *  be less than stored count if cap is smaller, but pending is fully drained. */
bool coding_task_ledger_take_pending_at(const char*           path,
                                        coding_task_closed_t* out,
                                        size_t                cap,
                                        size_t*               out_count,
                                        uint32_t*             out_dropped);

/** Format closures as a compact user-visible interrupt notice (caller frees),
 *  or NULL when nothing visible remains. Skips agent_stopped records. */
char* coding_task_ledger_format_closed(const coding_task_closed_t* records,
                                       size_t                      count,
                                       uint32_t                    dropped_count);

/** Reconcile + drain + format for a session id in one step (caller frees), or
 *  NULL when there is nothing to report. */
char* coding_task_ledger_reconcile_and_format(const char* session_id,
                                              const char* current_boot_id,
                                              int64_t     now_ms);

#ifdef __cplusplus
}
#endif
