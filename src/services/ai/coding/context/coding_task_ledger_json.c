#include "services/ai/coding/context/coding_task_ledger_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LEDGER_SCHEMA_VERSION 1

static void
copy_str(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) {
        return;
    }
    snprintf(dst, cap, "%s", src ? src : "");
}

csilk_json_t*
coding_task_ledger_to_json(const coding_task_ledger_t* led)
{
    csilk_json_t* root = csilk_json_object();
    if (!root) {
        return NULL;
    }
    csilk_json_add_int(root, "schema_version", LEDGER_SCHEMA_VERSION);
    csilk_json_add_int(root, "dropped_closure_count", (int64_t)led->dropped_closure_count);

    csilk_json_t* running = csilk_json_array();
    for (size_t i = 0; i < led->running_count; i++) {
        const coding_task_running_t* t = &led->running[i];
        csilk_json_t*                o = csilk_json_object();
        csilk_json_add_string(o, "daemon_boot_id", t->daemon_boot_id);
        csilk_json_add_string(o, "task_id", t->task_id);
        csilk_json_add_string(o, "kind", t->kind);
        csilk_json_add_string(o, "command", t->command);
        csilk_json_add_int(o, "pid", t->pid);
        csilk_json_add_string(o, "log_path", t->log_path);
        csilk_json_add_int(o, "started_at_ms", t->started_at_ms);
        csilk_json_add_int(o, "hard_limit_secs", t->hard_limit_secs);
        csilk_json_array_append(running, o);
    }
    csilk_json_add_array(root, "running_tasks", running);

    csilk_json_t* pending = csilk_json_array();
    for (size_t i = 0; i < led->pending_count; i++) {
        const coding_task_closed_t* c = &led->pending[i];
        csilk_json_t*               o = csilk_json_object();
        csilk_json_add_string(o, "task_id", c->task_id);
        csilk_json_add_string(o, "kind", c->kind);
        csilk_json_add_string(o, "command", c->command);
        csilk_json_add_string(o, "close_reason", coding_task_close_reason_name(c->close_reason));
        csilk_json_add_int(o, "duration_secs", c->duration_secs);
        csilk_json_add_string(o, "log_path", c->log_path);
        csilk_json_add_string(o, "incremental_tail", c->incremental_tail);
        csilk_json_add_bool(o, "has_exit_code", c->has_exit_code);
        csilk_json_add_int(o, "exit_code", c->exit_code);
        csilk_json_add_int(o, "closed_at_ms", c->closed_at_ms);
        csilk_json_array_append(pending, o);
    }
    csilk_json_add_array(root, "pending_closure", pending);

    csilk_json_t* logs = csilk_json_array();
    for (size_t i = 0; i < led->task_log_count; i++) {
        const coding_task_log_ref_t* l = &led->task_logs[i];
        csilk_json_t*                o = csilk_json_object();
        csilk_json_add_string(o, "task_id", l->task_id);
        csilk_json_add_string(o, "log_path", l->log_path);
        csilk_json_array_append(logs, o);
    }
    csilk_json_add_array(root, "task_logs", logs);
    return root;
}

bool
coding_task_ledger_from_json(csilk_json_t* root, coding_task_ledger_t* out)
{
    if (!root || !out || !csilk_json_is_object(root)) {
        return false;
    }
    const csilk_json_t* running = csilk_json_get_array(root, "running_tasks");
    const csilk_json_t* pending = csilk_json_get_array(root, "pending_closure");
    const csilk_json_t* logs = csilk_json_get_array(root, "task_logs");
    size_t              rn = running ? csilk_json_array_size(running) : 0;
    size_t              pn = pending ? csilk_json_array_size(pending) : 0;
    size_t              ln = logs ? csilk_json_array_size(logs) : 0;
    if (rn > 4096 || pn > 4096 || ln > 4096) {
        return false;
    }
    coding_task_ledger_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (rn > 0) {
        tmp.running = (coding_task_running_t*)calloc(rn, sizeof(*tmp.running));
        if (!tmp.running) {
            return false;
        }
    }
    if (pn > 0) {
        tmp.pending = (coding_task_closed_t*)calloc(pn, sizeof(*tmp.pending));
        if (!tmp.pending) {
            coding_task_ledger_free(&tmp);
            return false;
        }
    }
    if (ln > 0) {
        tmp.task_logs = (coding_task_log_ref_t*)calloc(ln, sizeof(*tmp.task_logs));
        if (!tmp.task_logs) {
            coding_task_ledger_free(&tmp);
            return false;
        }
    }
    tmp.running_count = rn;
    tmp.pending_count = pn;
    tmp.task_log_count = ln;
    double dropped = csilk_json_get_number(root, "dropped_closure_count");
    tmp.dropped_closure_count = dropped > 0 ? (uint32_t)dropped : 0;

    for (size_t i = 0; i < rn; i++) {
        const csilk_json_t* o = csilk_json_array_get(running, i);
        coding_task_running_t* t = &tmp.running[i];
        if (!o || !csilk_json_is_object(o)) {
            coding_task_ledger_free(&tmp);
            return false;
        }
        copy_str(t->daemon_boot_id, sizeof(t->daemon_boot_id), csilk_json_get_string(o, "daemon_boot_id"));
        copy_str(t->task_id, sizeof(t->task_id), csilk_json_get_string(o, "task_id"));
        copy_str(t->kind, sizeof(t->kind), csilk_json_get_string(o, "kind"));
        copy_str(t->command, sizeof(t->command), csilk_json_get_string(o, "command"));
        copy_str(t->log_path, sizeof(t->log_path), csilk_json_get_string(o, "log_path"));
        t->pid = (int)csilk_json_get_int(o, "pid");
        t->started_at_ms = csilk_json_get_int(o, "started_at_ms");
        t->hard_limit_secs = csilk_json_get_int(o, "hard_limit_secs");
    }
    for (size_t i = 0; i < pn; i++) {
        const csilk_json_t* o = csilk_json_array_get(pending, i);
        coding_task_closed_t* c = &tmp.pending[i];
        if (!o || !csilk_json_is_object(o)) {
            coding_task_ledger_free(&tmp);
            return false;
        }
        copy_str(c->task_id, sizeof(c->task_id), csilk_json_get_string(o, "task_id"));
        copy_str(c->kind, sizeof(c->kind), csilk_json_get_string(o, "kind"));
        copy_str(c->command, sizeof(c->command), csilk_json_get_string(o, "command"));
        c->close_reason = coding_task_close_reason_parse(csilk_json_get_string(o, "close_reason"));
        c->duration_secs = csilk_json_get_int(o, "duration_secs");
        copy_str(c->log_path, sizeof(c->log_path), csilk_json_get_string(o, "log_path"));
        copy_str(c->incremental_tail, sizeof(c->incremental_tail), csilk_json_get_string(o, "incremental_tail"));
        c->has_exit_code = csilk_json_get_bool(o, "has_exit_code");
        c->exit_code = (int)csilk_json_get_int(o, "exit_code");
        c->closed_at_ms = csilk_json_get_int(o, "closed_at_ms");
    }
    for (size_t i = 0; i < ln; i++) {
        const csilk_json_t* o = csilk_json_array_get(logs, i);
        coding_task_log_ref_t* l = &tmp.task_logs[i];
        if (!o || !csilk_json_is_object(o)) {
            coding_task_ledger_free(&tmp);
            return false;
        }
        copy_str(l->task_id, sizeof(l->task_id), csilk_json_get_string(o, "task_id"));
        copy_str(l->log_path, sizeof(l->log_path), csilk_json_get_string(o, "log_path"));
    }
    coding_task_ledger_free(out);
    *out = tmp;
    return true;
}

bool
coding_task_ledger_read_at(const char* path, coding_task_ledger_t* out)
{
    if (!path || !out) {
        return false;
    }
    coding_task_ledger_free(out);
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return true; /* missing => empty ledger */
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > 64 * 1024 * 1024) {
        fclose(fp);
        return false;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }
    char* raw = (char*)malloc((size_t)sz + 1);
    if (!raw) {
        fclose(fp);
        return false;
    }
    size_t got = sz > 0 ? fread(raw, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    raw[got] = '\0';
    csilk_json_t* root = csilk_json_parse_len(raw, got);
    free(raw);
    if (!root) {
        return false;
    }
    int64_t schema = csilk_json_get_int(root, "schema_version");
    bool    ok = (schema == LEDGER_SCHEMA_VERSION) && coding_task_ledger_from_json(root, out);
    csilk_json_free(root);
    return ok;
}

static int
mkdir_p(const char* path)
{
    if (!path || !path[0]) {
        return -1;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

bool
coding_task_ledger_write_atomic(const char* path, const coding_task_ledger_t* led)
{
    char* parent = strdup(path ? path : "");
    if (!parent) {
        return false;
    }
    char* slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        if (mkdir_p(parent) != 0) {
            free(parent);
            return false;
        }
    }
    free(parent);

    csilk_json_t* root = coding_task_ledger_to_json(led);
    if (!root) {
        return false;
    }
    size_t len = 0;
    char*  bytes = csilk_json_serialize(root, &len);
    csilk_json_free(root);
    if (!bytes) {
        return false;
    }
    char tmp_path[PATH_MAX];
    int  n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        free(bytes);
        return false;
    }
    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        free(bytes);
        return false;
    }
    fchmod(fd, 0600);
    size_t off = 0;
    bool   ok = true;
    while (off < len) {
        ssize_t w = write(fd, bytes + off, len - off);
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w <= 0) {
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    if (ok && fsync(fd) != 0) {
        ok = false;
    }
    if (close(fd) != 0) {
        ok = false;
    }
    free(bytes);
    if (!ok || rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
}
