/**
 * @file test_ai_task_ledger_units.c
 * @brief Unit tests for the session task ledger: atomic persistence, pending
 *        closure FIFO caps, boot-id reconciliation on restart, bounded log tail
 *        snapshots and interrupt notice formatting.
 */
#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_task_ledger.h"
#include "services/ai/coding/tools/coding_tools_exec_ledger.h"
#include "services/ai/tools/context.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char*
read_file(const char* path)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, fp);
    buf[n] = '\0';
    fclose(fp);
    return buf;
}

static void
write_file(const char* path, const char* text)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    fputs(text, fp);
    fclose(fp);
}

static bool
utf8_valid(const char* s)
{
    const unsigned char* p = (const unsigned char*)s;
    while (*p) {
        if (*p < 0x80) {
            p++;
            continue;
        }
        size_t need = 0;
        if ((*p & 0xE0) == 0xC0) {
            need = 1;
        } else if ((*p & 0xF0) == 0xE0) {
            need = 2;
        } else if ((*p & 0xF8) == 0xF0) {
            need = 3;
        } else {
            return false;
        }
        p++;
        for (size_t i = 0; i < need; i++) {
            if ((*p & 0xC0) != 0x80) {
                return false;
            }
            p++;
        }
    }
    return true;
}

static char*
make_temp_dir(char* template)
{
    char* dir = mkdtemp(template);
    assert(dir != NULL);
    return dir;
}

static void
make_running(coding_task_running_t* t,
             const char*            boot_id,
             const char*            task_id,
             const char*            log_path,
             int64_t                started_at_ms)
{
    memset(t, 0, sizeof(*t));
    snprintf(t->daemon_boot_id, sizeof(t->daemon_boot_id), "%s", boot_id);
    snprintf(t->task_id, sizeof(t->task_id), "%s", task_id);
    snprintf(t->kind, sizeof(t->kind), "shell");
    snprintf(t->command, sizeof(t->command), "sleep 30 # %s", task_id);
    snprintf(t->log_path, sizeof(t->log_path), "%s", log_path ? log_path : "-");
    t->pid = 4242;
    t->started_at_ms = started_at_ms;
    t->hard_limit_secs = 0;
}

static void
make_closed(coding_task_closed_t* r,
            const char*            task_id,
            coding_task_close_reason_t reason,
            const char*            tail)
{
    memset(r, 0, sizeof(*r));
    snprintf(r->task_id, sizeof(r->task_id), "%s", task_id);
    snprintf(r->kind, sizeof(r->kind), "shell");
    snprintf(r->command, sizeof(r->command), "cmd %s", task_id);
    r->close_reason = reason;
    r->duration_secs = 42;
    snprintf(r->log_path, sizeof(r->log_path), "%s", "/tmp/does-not-matter.log");
    snprintf(r->incremental_tail, sizeof(r->incremental_tail), "%s", tail ? tail : "");
    r->closed_at_ms = 123456;
}

static void
test_tail_truncation_and_log_read(void)
{
    /* UTF-8 safe suffix truncation */
    const char* raw = "abc\xe4\xb8\xad"; /* "abc中" -> 6 bytes */
    char*       t4 = coding_task_ledger_truncate_tail_utf8(raw, 4);
    assert(t4 != NULL && strcmp(t4, "c\xe4\xb8\xad") == 0 && strlen(t4) == 4);
    free(t4);
    char* t6 = coding_task_ledger_truncate_tail_utf8(raw, 6);
    assert(t6 != NULL && strcmp(t6, raw) == 0);
    free(t6);
    char* t20 = coding_task_ledger_truncate_tail_utf8(raw, 20);
    assert(t20 != NULL && strcmp(t20, raw) == 0);
    free(t20);
    char* tiny = coding_task_ledger_truncate_tail_utf8(raw, 2);
    assert(tiny != NULL && strlen(tiny) <= 2 && utf8_valid(tiny));
    free(tiny);

    char tmpl[] = "/tmp/pico-task-ledger-log-XXXXXX";
    char* dir = make_temp_dir(tmpl);
    char  log_path[1024];
    snprintf(log_path, sizeof(log_path), "%s/run.log", dir);
    FILE* fp = fopen(log_path, "wb");
    assert(fp != NULL);
    for (int i = 0; i < 600; i++) {
        fprintf(fp, "line_%03d payload\n", i);
    }
    fclose(fp);

    char* tail = coding_task_ledger_read_log_tail_bounded(log_path, 120);
    assert(tail != NULL);
    assert(strlen(tail) <= 120);
    assert(strstr(tail, "line_599") != NULL);
    assert(strstr(tail, "line_000") == NULL);
    size_t lines = 0;
    for (const char* p = tail; *p; p++) {
        if (*p == '\n') {
            lines++;
        }
    }
    assert(lines <= 16);

    char* missing = coding_task_ledger_read_log_tail_bounded("/tmp/definitely-missing-ledger-log", 64);
    assert(missing != NULL && missing[0] == '\0');
    free(missing);
    free(tail);

    char cleanup[1200];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", dir);
    assert(system(cleanup) == 0);
    printf("[PASS] tail truncation and bounded log tail read\n");
}

static void
test_path_and_persistence_ops(void)
{
    char tmpl[] = "/tmp/pico-task-ledger-path-XXXXXX";
    char* root = make_temp_dir(tmpl);
    char  sess_dir[1024];
    snprintf(sess_dir, sizeof(sess_dir), "%s/sessions", root);
    setenv("PICO_AGENT_SESSION_DIR", sess_dir, 1);

    char* path = coding_task_ledger_path("sess_abc-1");
    assert(path != NULL);
    char expected[1200];
    snprintf(expected, sizeof(expected), "%s/sess_abc-1.tasks.json", sess_dir);
    assert(strcmp(path, expected) == 0);
    assert(coding_task_ledger_path("../evil") == NULL);
    assert(coding_task_ledger_path("") == NULL);

    coding_task_ledger_t* led = (coding_task_ledger_t*)calloc(1, sizeof(*led));
    assert(led != NULL);
    assert(coding_task_ledger_read_at(path, led)); /* missing => empty */
    assert(led->running_count == 0 && led->pending_count == 0 && led->task_log_count == 0);

    char                       log_path[1024];
    snprintf(log_path, sizeof(log_path), "%s/run.log", root);
    coding_task_running_t t1;
    make_running(&t1, "boot-a", "task_a", log_path, 1000);
    assert(coding_task_ledger_upsert_running_at(path, &t1));
    assert(coding_task_ledger_read_at(path, led));
    assert(led->running_count == 1);
    assert(strcmp(led->running[0].task_id, "task_a") == 0);
    assert(strcmp(led->running[0].command, "sleep 30 # task_a") == 0);
    assert(led->task_log_count == 1 && strcmp(led->task_logs[0].task_id, "task_a") == 0);

    struct stat st;
    assert(stat(path, &st) == 0 && S_ISREG(st.st_mode));
    assert((st.st_mode & 0777) == 0600);

    /* Upsert replaces same task id instead of duplicating. */
    snprintf(t1.command, sizeof(t1.command), "updated command");
    assert(coding_task_ledger_upsert_running_at(path, &t1));
    assert(coding_task_ledger_read_at(path, led));
    assert(led->running_count == 1);
    assert(strcmp(led->running[0].command, "updated command") == 0);

    bool removed = false;
    assert(coding_task_ledger_remove_running_at(path, "task_a", &removed));
    assert(removed);
    assert(coding_task_ledger_read_at(path, led));
    assert(led->running_count == 0);
    /* task_logs survive removal of the running entry. */
    assert(led->task_log_count == 1);
    removed = true;
    assert(coding_task_ledger_remove_running_at(path, "task_a", &removed));
    assert(!removed);

    /* Corrupt JSON is surfaced as a read error. */
    char* corrupt_path = coding_task_ledger_path("sess_corrupt");
    assert(corrupt_path != NULL);
    write_file(corrupt_path, "{not valid json");
    assert(!coding_task_ledger_read_at(corrupt_path, led));
    char* raw = read_file(corrupt_path);
    assert(raw != NULL && strcmp(raw, "{not valid json") == 0);
    free(raw);

    coding_task_ledger_purge_session("sess_abc-1");
    assert(access(path, F_OK) != 0);

    free(corrupt_path);
    free(path);
    coding_task_ledger_free(led);
    free(led);
    unsetenv("PICO_AGENT_SESSION_DIR");
    char cleanup[1200];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", root);
    assert(system(cleanup) == 0);
    printf("[PASS] ledger path, atomic persistence and upsert/remove ops\n");
}

static void
test_pending_caps_and_log_refs(void)
{
    char tmpl[] = "/tmp/pico-task-ledger-caps-XXXXXX";
    char* root = make_temp_dir(tmpl);
    char  path[1024];
    snprintf(path, sizeof(path), "%s/sess_caps.tasks.json", root);

    /* Build a >2KiB UTF-8 tail to exercise truncation. */
    size_t tail_len = 3000;
    char*  big_tail = (char*)malloc(tail_len * 3 + 1);
    assert(big_tail != NULL);
    size_t pos = 0;
    for (int i = 0; i < 400; i++) {
        memcpy(big_tail + pos, "\xe4\xb8\xad", 3);
        pos += 3;
    }
    big_tail[pos] = '\0';

    for (int i = 0; i < 18; i++) {
        char                 id[32];
        char                 lp[512];
        coding_task_closed_t rec;
        snprintf(id, sizeof(id), "t%02d", i);
        snprintf(lp, sizeof(lp), "%s/logs/%s.log", root, id);
        make_closed(&rec, id, CODING_TASK_CLOSE_DAEMON_RESTARTED, big_tail);
        snprintf(rec.log_path, sizeof(rec.log_path), "%s", lp);
        rec.duration_secs = i;
        assert(coding_task_ledger_record_closed_at(path, &rec));
    }
    coding_task_ledger_t* led = (coding_task_ledger_t*)calloc(1, sizeof(*led));
    assert(led != NULL);
    assert(coding_task_ledger_read_at(path, led));
    assert(led->pending_count == CODING_TASK_LEDGER_MAX_PENDING);
    assert(led->dropped_closure_count == 2);
    assert(strcmp(led->pending[0].task_id, "t02") == 0);
    assert(strcmp(led->pending[15].task_id, "t17") == 0);
    assert(strlen(led->pending[0].incremental_tail) <= CODING_TASK_LEDGER_TAIL_BYTES);
    assert(strlen(led->pending[0].incremental_tail) > 0);
    assert(utf8_valid(led->pending[0].incremental_tail));
    assert(led->task_log_count == 18);

    /* Continue to 70 closures: pending keeps newest 16, log refs cap at 64. */
    for (int i = 18; i < 70; i++) {
        char                 id[32];
        char                 lp[512];
        coding_task_closed_t rec;
        snprintf(id, sizeof(id), "t%02d", i);
        snprintf(lp, sizeof(lp), "%s/logs/%s.log", root, id);
        make_closed(&rec, id, CODING_TASK_CLOSE_DAEMON_RESTARTED, "small tail");
        snprintf(rec.log_path, sizeof(rec.log_path), "%s", lp);
        assert(coding_task_ledger_record_closed_at(path, &rec));
    }
    assert(coding_task_ledger_read_at(path, led));
    assert(led->pending_count == CODING_TASK_LEDGER_MAX_PENDING);
    assert(led->dropped_closure_count == 70 - CODING_TASK_LEDGER_MAX_PENDING);
    assert(strcmp(led->pending[0].task_id, "t54") == 0);
    assert(strcmp(led->pending[15].task_id, "t69") == 0);
    assert(led->task_log_count == CODING_TASK_LEDGER_MAX_LOGS);
    assert(strcmp(led->task_logs[led->task_log_count - 1].task_id, "t69") == 0);

    /* Empty / "-" log paths are ignored by the log-ref tracker. */
    char path2[1024];
    snprintf(path2, sizeof(path2), "%s/sess_nolog.tasks.json", root);
    coding_task_running_t t;
    make_running(&t, "boot", "nolog", "-", 10);
    assert(coding_task_ledger_upsert_running_at(path2, &t));
    assert(coding_task_ledger_read_at(path2, led));
    assert(led->running_count == 1 && led->task_log_count == 0);

    coding_task_ledger_free(led);
    free(led);
    free(big_tail);
    char cleanup[1200];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", root);
    assert(system(cleanup) == 0);
    printf("[PASS] pending FIFO cap, dropped counter and task log reference cap\n");
}

static void
test_reconcile_take_and_format(void)
{
    char tmpl[] = "/tmp/pico-task-ledger-reconcile-XXXXXX";
    char* root = make_temp_dir(tmpl);
    char  path[1024];
    char  log_path[1024];
    snprintf(path, sizeof(path), "%s/sess_rec.tasks.json", root);
    snprintf(log_path, sizeof(log_path), "%s/old.log", root);
    write_file(log_path, "build output line 1\nbuild output line 2\n");

    coding_task_running_t old_task;
    coding_task_running_t cur_task;
    make_running(&old_task, "boot-old", "old_1", log_path, 1000);
    make_running(&cur_task, "boot-new", "cur_1", "-", 2000);
    assert(coding_task_ledger_upsert_running_at(path, &old_task));
    assert(coding_task_ledger_upsert_running_at(path, &cur_task));

    size_t moved = 999;
    assert(coding_task_ledger_reconcile_restart_at(path, "boot-new", 61000, &moved) == 0);
    assert(moved == 1);
    coding_task_ledger_t* led = (coding_task_ledger_t*)calloc(1, sizeof(*led));
    assert(led != NULL);
    assert(coding_task_ledger_read_at(path, led));
    assert(led->running_count == 1);
    assert(strcmp(led->running[0].task_id, "cur_1") == 0);
    assert(led->pending_count == 1);
    coding_task_closed_t* rec = &led->pending[0];
    assert(strcmp(rec->task_id, "old_1") == 0);
    assert(rec->close_reason == CODING_TASK_CLOSE_DAEMON_RESTARTED);
    assert(rec->duration_secs == 60);
    assert(rec->closed_at_ms == 61000);
    assert(strstr(rec->incremental_tail, "build output line 2") != NULL);
    assert(strcmp(rec->log_path, log_path) == 0);

    /* Second reconcile is a no-op (all remaining tasks match current boot). */
    moved = 999;
    assert(coding_task_ledger_reconcile_restart_at(path, "boot-new", 70000, &moved) == 0);
    assert(moved == 0);

    coding_task_closed_t taken[CODING_TASK_LEDGER_MAX_PENDING];
    size_t               taken_count = 0;
    uint32_t             dropped = 0;
    assert(coding_task_ledger_take_pending_at(path, taken, 16, &taken_count, &dropped));
    assert(taken_count == 1 && dropped == 0);
    assert(strcmp(taken[0].task_id, "old_1") == 0);
    assert(coding_task_ledger_read_at(path, led));
    assert(led->pending_count == 0 && led->dropped_closure_count == 0);
    assert(coding_task_ledger_take_pending_at(path, taken, 16, &taken_count, &dropped));
    assert(taken_count == 0 && dropped == 0);

    /* Format statuses, skip agent_stopped, cap tail to first 12 lines, note drops. */
    coding_task_closed_t fmt[3];
    char                 many_lines[512] = {0};
    for (int i = 1; i <= 20; i++) {
        char line[32];
        snprintf(line, sizeof(line), "tail_%02d\n", i);
        strncat(many_lines, line, sizeof(many_lines) - strlen(many_lines) - 1);
    }
    make_closed(&fmt[0], "fmt_daemon", CODING_TASK_CLOSE_DAEMON_RESTARTED, many_lines);
    snprintf(fmt[0].log_path, sizeof(fmt[0].log_path), "%s", "/logs/retained.log");
    fmt[0].duration_secs = 75;
    make_closed(&fmt[1], "fmt_agent", CODING_TASK_CLOSE_AGENT_STOPPED, "should-not-appear");
    make_closed(&fmt[2], "fmt_done", CODING_TASK_CLOSE_DETACHED_EXITED, "clean tail");
    fmt[2].has_exit_code = true;
    fmt[2].exit_code = 0;

    char* text = coding_task_ledger_format_closed(fmt, 3, 2);
    assert(text != NULL);
    assert(strstr(text, "fmt_daemon") != NULL);
    assert(strstr(text, "Interrupted by Daemon restart") != NULL);
    assert(strstr(text, "/logs/retained.log") != NULL);
    assert(strstr(text, "tail_01") != NULL);
    assert(strstr(text, "tail_12") == NULL || strstr(text, "tail_13") == NULL);
    assert(strstr(text, "fmt_done") != NULL);
    assert(strstr(text, "Completed while turn was idle (Exit Code 0)") != NULL);
    assert(strstr(text, "fmt_agent") == NULL);
    assert(strstr(text, "should-not-appear") == NULL);
    assert(strstr(text, "2 earlier closures dropped") != NULL);
    free(text);

    coding_task_ledger_free(led);
    free(led);
    char cleanup[1200];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", root);
    assert(system(cleanup) == 0);
    printf("[PASS] boot-id reconcile, pending drain and interrupt formatting\n");
}

static void
test_reconcile_and_format_end_to_end(void)
{
    char tmpl[] = "/tmp/pico-task-ledger-e2e-XXXXXX";
    char* root = make_temp_dir(tmpl);
    char  sess_dir[1024];
    snprintf(sess_dir, sizeof(sess_dir), "%s/sessions", root);
    setenv("PICO_AGENT_SESSION_DIR", sess_dir, 1);

    char* path = coding_task_ledger_path("sess_e2e");
    assert(path != NULL);
    char log_path[1024];
    snprintf(log_path, sizeof(log_path), "%s/task.log", root);
    write_file(log_path, "interesting failure detail\n");

    coding_task_running_t t;
    make_running(&t, "old-boot", "bg_77", log_path, 5000);
    assert(coding_task_ledger_upsert_running_at(path, &t));

    char* notice = coding_task_ledger_reconcile_and_format("sess_e2e", "new-boot", 95000);
    assert(notice != NULL);
    assert(strstr(notice, "bg_77") != NULL);
    assert(strstr(notice, "Interrupted by Daemon restart") != NULL);
    assert(strstr(notice, "interesting failure detail") != NULL);
    free(notice);

    /* Pending closures are drained once. */
    assert(coding_task_ledger_reconcile_and_format("sess_e2e", "new-boot", 96000) == NULL);

    /* Session purge removes the ledger file. */
    coding_task_ledger_purge_session("sess_e2e");
    assert(access(path, F_OK) != 0);

    /* Boot id default is pid-<pid>, env override honored. */
    char boot[CODING_TASK_LEDGER_BOOT_ID_CAP];
    setenv("PICO_AGENT_BOOT_ID", "my-custom-boot", 1);
    coding_task_ledger_boot_id(boot, sizeof(boot));
    assert(strcmp(boot, "my-custom-boot") == 0);
    unsetenv("PICO_AGENT_BOOT_ID");
    coding_task_ledger_boot_id(boot, sizeof(boot));
    char expected_boot[64];
    snprintf(expected_boot, sizeof(expected_boot), "pid-%ld", (long)getpid());
    assert(strcmp(boot, expected_boot) == 0);

    free(path);
    unsetenv("PICO_AGENT_SESSION_DIR");
    char cleanup[1200];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", root);
    assert(system(cleanup) == 0);
    printf("[PASS] reconcile-and-format end-to-end and session purge\n");
}

typedef struct {
    const char* path;
    int         tid;
} upsert_thread_arg_t;

static void*
upsert_thread_worker(void* arg)
{
    upsert_thread_arg_t* a = (upsert_thread_arg_t*)arg;
    for (int j = 0; j < 4; j++) {
        char                  id[64];
        coding_task_running_t t;
        snprintf(id, sizeof(id), "c%d_%d", a->tid, j);
        make_running(&t, "boot-conc", id, "-", 100 + j);
        assert(coding_task_ledger_upsert_running_at(a->path, &t));
    }
    return NULL;
}

static void
test_concurrent_upserts(void)
{
    char tmpl[] = "/tmp/pico-task-ledger-conc-XXXXXX";
    char* root = make_temp_dir(tmpl);
    char  path[1024];
    snprintf(path, sizeof(path), "%s/sess_conc.tasks.json", root);

    pthread_t           threads[8];
    upsert_thread_arg_t args[8];
    for (int i = 0; i < 8; i++) {
        args[i].path = path;
        args[i].tid = i;
        assert(pthread_create(&threads[i], NULL, upsert_thread_worker, &args[i]) == 0);
    }
    for (int i = 0; i < 8; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
    }

    coding_task_ledger_t* led = (coding_task_ledger_t*)calloc(1, sizeof(*led));
    assert(led != NULL);
    assert(coding_task_ledger_read_at(path, led));
    assert(led->running_count == 32);
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 4; j++) {
            char id[64];
            snprintf(id, sizeof(id), "c%d_%d", i, j);
            bool found = false;
            for (size_t k = 0; k < led->running_count; k++) {
                if (strcmp(led->running[k].task_id, id) == 0) {
                    found = true;
                    break;
                }
            }
            assert(found);
        }
    }
    coding_task_ledger_free(led); /* deep-owned members need free, not just the struct */
    free(led);
    char cleanup[1200];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", root);
    assert(system(cleanup) == 0);
    printf("[PASS] concurrent ledger upserts serialize atomically\n");
}

static void
test_bg_tool_ledger_hooks(void)
{
    char tmpl[] = "/tmp/pico-task-ledger-tools-XXXXXX";
    char* root = make_temp_dir(tmpl);
    setenv("PICO_AGENT_SESSION_DIR", root, 1);
    setenv("PICO_AGENT_BOOT_ID", "boot-tools", 1);

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.task_session_id, sizeof(ctx.task_session_id), "%s", "sess_tools");

    coding_bg_ledger_report_start(&ctx, "bg_42", "exec", "sleep 10", 120);
    char* path = coding_task_ledger_path("sess_tools");
    assert(path != NULL);
    coding_task_ledger_t* led = (coding_task_ledger_t*)calloc(1, sizeof(*led));
    assert(led != NULL);
    assert(coding_task_ledger_read_at(path, led));
    assert(led->running_count == 1);
    assert(strcmp(led->running[0].task_id, "bg_42") == 0);
    assert(strcmp(led->running[0].kind, "exec") == 0);
    assert(strcmp(led->running[0].command, "sleep 10") == 0);
    assert(strcmp(led->running[0].daemon_boot_id, "boot-tools") == 0);
    assert(led->running[0].hard_limit_secs == 120);
    coding_task_ledger_free(led);
    free(led);

    coding_bg_ledger_report_end(&ctx, "bg_42");
    led = (coding_task_ledger_t*)calloc(1, sizeof(*led));
    assert(coding_task_ledger_read_at(path, led));
    assert(led->running_count == 0);
    coding_task_ledger_free(led);
    free(led);

    /* Empty task session id is a silent no-op. */
    ctx.task_session_id[0] = '\0';
    coding_bg_ledger_report_start(&ctx, "bg_43", "exec", "true", 0);
    coding_bg_ledger_report_end(&ctx, "bg_43");

    free(path);
    unsetenv("PICO_AGENT_SESSION_DIR");
    unsetenv("PICO_AGENT_BOOT_ID");
    char cleanup[1200];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", root);
    assert(system(cleanup) == 0);
    printf("[PASS] background tool ledger hook records and clears running task\n");
}

int
main(void)
{
    test_tail_truncation_and_log_read();
    test_path_and_persistence_ops();
    test_pending_caps_and_log_refs();
    test_reconcile_take_and_format();
    test_reconcile_and_format_end_to_end();
    test_concurrent_upserts();
    test_bg_tool_ledger_hooks();
    printf("ALL task ledger unit tests PASSED\n");
    return 0;
}
