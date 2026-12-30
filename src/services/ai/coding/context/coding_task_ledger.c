#include "services/ai/coding/context/coding_task_ledger_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char*
coding_task_close_reason_name(coding_task_close_reason_t reason)
{
    switch (reason) {
    case CODING_TASK_CLOSE_USER_STOP_TURN:
        return "user_stop_turn";
    case CODING_TASK_CLOSE_CLIENT_DISCONNECTED:
        return "client_disconnected";
    case CODING_TASK_CLOSE_DETACHED_EXITED:
        return "detached_exited";
    case CODING_TASK_CLOSE_HARD_TIMEOUT:
        return "hard_timeout";
    case CODING_TASK_CLOSE_KILLED:
        return "killed";
    case CODING_TASK_CLOSE_AGENT_STOPPED:
        return "agent_stopped";
    case CODING_TASK_CLOSE_DAEMON_RESTARTED:
        return "daemon_restarted";
    }
    return "daemon_restarted";
}

coding_task_close_reason_t
coding_task_close_reason_parse(const char* name)
{
    if (!name) {
        return CODING_TASK_CLOSE_DAEMON_RESTARTED;
    }
    if (strcmp(name, "user_stop_turn") == 0) {
        return CODING_TASK_CLOSE_USER_STOP_TURN;
    }
    if (strcmp(name, "client_disconnected") == 0) {
        return CODING_TASK_CLOSE_CLIENT_DISCONNECTED;
    }
    if (strcmp(name, "detached_exited") == 0) {
        return CODING_TASK_CLOSE_DETACHED_EXITED;
    }
    if (strcmp(name, "hard_timeout") == 0) {
        return CODING_TASK_CLOSE_HARD_TIMEOUT;
    }
    if (strcmp(name, "killed") == 0) {
        return CODING_TASK_CLOSE_KILLED;
    }
    if (strcmp(name, "agent_stopped") == 0) {
        return CODING_TASK_CLOSE_AGENT_STOPPED;
    }
    return CODING_TASK_CLOSE_DAEMON_RESTARTED;
}

static bool
is_safe_session_id(const char* id)
{
    if (!id || !id[0]) {
        return false;
    }
    for (const char* p = id; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

static bool
session_dir(char* out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    const char* env_dir = getenv("PICO_AGENT_SESSION_DIR");
    if (env_dir && env_dir[0]) {
        return snprintf(out, cap, "%s", env_dir) < (int)cap;
    }
    const char* pico_home = getenv("PICO_AGENT_HOME");
    if (pico_home && pico_home[0]) {
        return snprintf(out, cap, "%s/sessions", pico_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent/sessions", home) < (int)cap;
    }
    return snprintf(out, cap, "/tmp/pico-agent-sessions") < (int)cap;
}

char*
coding_task_ledger_path(const char* session_id)
{
    if (!is_safe_session_id(session_id)) {
        return NULL;
    }
    char dir[PATH_MAX];
    if (!session_dir(dir, sizeof(dir))) {
        return NULL;
    }
    size_t need = strlen(dir) + strlen(session_id) + 16;
    char*  path = (char*)malloc(need);
    if (!path) {
        return NULL;
    }
    snprintf(path, need, "%s/%s.tasks.json", dir, session_id);
    return path;
}

void
coding_task_ledger_purge_session(const char* session_id)
{
    char* path = coding_task_ledger_path(session_id);
    if (path) {
        unlink(path);
        free(path);
    }
}

void
coding_task_ledger_boot_id(char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    const char* env = getenv("PICO_AGENT_BOOT_ID");
    if (env && env[0]) {
        snprintf(out, cap, "%s", env);
        return;
    }
    snprintf(out, cap, "pid-%ld", (long)getpid());
}

void
coding_task_ledger_free(coding_task_ledger_t* ledger)
{
    if (!ledger) {
        return;
    }
    free(ledger->running);
    free(ledger->pending);
    free(ledger->task_logs);
    memset(ledger, 0, sizeof(*ledger));
}

char*
coding_task_ledger_truncate_tail_utf8(const char* raw, size_t max_bytes)
{
    if (!raw) {
        return strdup("");
    }
    size_t len = strlen(raw);
    if (len <= max_bytes) {
        return strdup(raw);
    }
    size_t start = len - max_bytes;
    /* Advance to a UTF-8 leading byte so the suffix starts on a boundary. */
    while (start < len && (((unsigned char)raw[start]) & 0xC0) == 0x80) {
        start++;
    }
    if (start >= len) {
        return strdup("");
    }
    return strdup(raw + start);
}

char*
coding_task_ledger_read_log_tail_bounded(const char* log_path, size_t max_bytes)
{
    if (!log_path || !log_path[0] || strcmp(log_path, "-") == 0) {
        return strdup("");
    }
    FILE* fp = fopen(log_path, "rb");
    if (!fp) {
        return strdup("");
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return strdup("");
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return strdup("");
    }
    size_t window = max_bytes * 2;
    if (window < 4096) {
        window = 4096;
    }
    size_t fsize = (size_t)sz;
    size_t start = fsize > window ? fsize - window : 0;
    if (fseek(fp, (long)start, SEEK_SET) != 0) {
        fclose(fp);
        return strdup("");
    }
    size_t to_read = fsize - start;
    char*  buf = (char*)malloc(to_read + 1);
    if (!buf) {
        fclose(fp);
        return strdup("");
    }
    size_t got = to_read > 0 ? fread(buf, 1, to_read, fp) : 0;
    fclose(fp);
    buf[got] = '\0';

    /* Keep the last <= 16 lines. */
    size_t lines = 0;
    char*  p = buf + got;
    while (p > buf) {
        p--;
        if (*p == '\n') {
            if (p == buf + got - 1) {
                continue; /* trailing newline */
            }
            lines++;
            if (lines >= 16) {
                p++;
                break;
            }
        }
    }
    char* tail = coding_task_ledger_truncate_tail_utf8(p, max_bytes);
    free(buf);
    return tail;
}
