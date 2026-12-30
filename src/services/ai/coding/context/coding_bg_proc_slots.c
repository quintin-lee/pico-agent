#include "services/ai/coding/context/coding_bg_proc_slots_priv.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t  s_bg_lock = PTHREAD_MUTEX_INITIALIZER;
static coding_bg_slot_t s_slots[CODING_BG_MAX_PROCS];
static unsigned         s_seq = 0;

void
coding_bg_proc_priv_lock(void)
{
    pthread_mutex_lock(&s_bg_lock);
}

void
coding_bg_proc_priv_unlock(void)
{
    pthread_mutex_unlock(&s_bg_lock);
}

coding_bg_slot_t*
coding_bg_proc_priv_slots(void)
{
    return s_slots;
}

unsigned
coding_bg_proc_priv_next_seq(void)
{
    s_seq++;
    return s_seq;
}

int64_t
coding_bg_proc_priv_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void
slot_append_locked(coding_bg_slot_t* s, const char* data, size_t len)
{
    if (!s || !s->buf || !data || len == 0) {
        return;
    }
    s->total_output_bytes += len;
    if (len >= CODING_BG_BUF_CAP) {
        data += (len - CODING_BG_BUF_CAP);
        len = CODING_BG_BUF_CAP;
        s->buf_len = 0;
        s->read_cursor = 0;
    } else if (s->buf_len + len > CODING_BG_BUF_CAP) {
        size_t drop = (s->buf_len + len) - CODING_BG_BUF_CAP;
        if (drop >= s->buf_len) {
            s->buf_len = 0;
            s->read_cursor = 0;
        } else {
            memmove(s->buf, s->buf + drop, s->buf_len - drop);
            s->buf_len -= drop;
            s->read_cursor = (s->read_cursor > drop) ? (s->read_cursor - drop) : 0;
        }
    }
    memcpy(s->buf + s->buf_len, data, len);
    s->buf_len += len;
}

void
coding_bg_proc_priv_slot_drain_locked(coding_bg_slot_t* s)
{
    if (!s || s->out_fd < 0) {
        return;
    }
    char tmp[4096];
    for (;;) {
        ssize_t n = read(s->out_fd, tmp, sizeof(tmp));
        if (n > 0 && (size_t)n <= sizeof(tmp)) {
            slot_append_locked(s, tmp, (size_t)n);
        } else if (n == 0) {
            if (s->out_fd != s->in_fd) {
                close(s->out_fd);
            }
            s->out_fd = -1;
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EIO && s->is_pty) {
                /* Linux PTY returns EIO once the slave side closes */
                if (s->out_fd != s->in_fd) {
                    close(s->out_fd);
                }
                s->out_fd = -1;
                break;
            }
            if (s->out_fd != s->in_fd) {
                close(s->out_fd);
            }
            s->out_fd = -1;
            break;
        }
    }
}

void
coding_bg_proc_priv_slot_reap_locked(coding_bg_slot_t* s)
{
    if (!s || !s->running || s->stopping || s->pid <= 0) {
        return;
    }
    int   st = 0;
    pid_t w = waitpid(s->pid, &st, WNOHANG);
    if (w == s->pid) {
        s->running = false;
        if (WIFEXITED(st)) {
            s->exit_code = WEXITSTATUS(st);
        } else if (WIFSIGNALED(st)) {
            s->exit_code = 128 + WTERMSIG(st);
        } else {
            s->exit_code = -1;
        }
        if (s->in_fd >= 0) {
            if (s->in_fd != s->out_fd) {
                close(s->in_fd);
            }
            s->in_fd = -1;
        }
    }
}

char*
coding_bg_proc_priv_slot_consume_locked(coding_bg_slot_t* s)
{
    if (!s || !s->buf || s->read_cursor >= s->buf_len) {
        return strdup("");
    }
    size_t n = s->buf_len - s->read_cursor;
    char*  out = (char*)malloc(n + 1);
    if (!out) {
        return strdup("");
    }
    memcpy(out, s->buf + s->read_cursor, n);
    out[n] = '\0';
    s->read_cursor = s->buf_len;
    return out;
}

coding_bg_slot_t*
coding_bg_proc_priv_find_slot_locked(const char* proc_id)
{
    if (!proc_id || !proc_id[0]) {
        return NULL;
    }
    char* endp = NULL;
    long  num_id = strtol(proc_id, &endp, 10);
    bool  is_numeric = (endp && endp != proc_id && *endp == '\0' && num_id > 0);
    for (size_t i = 0; i < CODING_BG_MAX_PROCS; i++) {
        if (!s_slots[i].used) {
            continue;
        }
        if (strcmp(s_slots[i].proc_id, proc_id) == 0) {
            return &s_slots[i];
        }
        if (is_numeric && s_slots[i].session_id == (int)num_id) {
            return &s_slots[i];
        }
    }
    return NULL;
}

int
coding_bg_proc_get_session_id(const char* proc_id)
{
    coding_bg_proc_priv_lock();
    coding_bg_slot_t* s = coding_bg_proc_priv_find_slot_locked(proc_id);
    int               sid = s ? s->session_id : -1;
    coding_bg_proc_priv_unlock();
    return sid;
}

int
coding_bg_proc_get_info(const char* proc_id, coding_bg_proc_info_t* out)
{
    if (!out || !proc_id || !proc_id[0]) {
        return -1;
    }
    coding_bg_proc_priv_lock();
    coding_bg_slot_t* s = coding_bg_proc_priv_find_slot_locked(proc_id);
    if (!s) {
        coding_bg_proc_priv_unlock();
        return -1;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->proc_id, sizeof(out->proc_id), "%s", s->proc_id);
    out->session_id = s->session_id;
    out->pid = s->pid;
    snprintf(out->command, sizeof(out->command), "%s", s->command);
    snprintf(out->cwd, sizeof(out->cwd), "%s", s->cwd);
    out->running = s->running;
    out->is_pty = s->is_pty;
    out->exit_code = s->exit_code;
    out->started_at = s->started_at;
    out->total_output_bytes = s->total_output_bytes;
    coding_bg_proc_priv_unlock();
    return 0;
}

void
coding_bg_proc_priv_slot_free_locked(coding_bg_slot_t* s)
{
    if (s->out_fd >= 0 && s->out_fd != s->in_fd) {
        close(s->out_fd);
    }
    if (s->in_fd >= 0) {
        close(s->in_fd);
    }
    s->in_fd = -1;
    s->out_fd = -1;
    free(s->buf);
    memset(s, 0, sizeof(*s));
    s->in_fd = -1;
    s->out_fd = -1;
}

size_t
coding_bg_proc_list(coding_bg_proc_info_t* out, size_t max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    coding_bg_proc_priv_lock();
    size_t count = 0;
    for (int i = 0; i < CODING_BG_MAX_PROCS && count < max_items; i++) {
        if (!s_slots[i].used) {
            continue;
        }
        if (s_slots[i].running) {
            coding_bg_proc_priv_slot_drain_locked(&s_slots[i]);
            coding_bg_proc_priv_slot_reap_locked(&s_slots[i]);
        }
        memset(&out[count], 0, sizeof(out[count]));
        snprintf(out[count].proc_id, sizeof(out[count].proc_id), "%s", s_slots[i].proc_id);
        out[count].session_id = s_slots[i].session_id;
        out[count].pid = s_slots[i].pid;
        snprintf(out[count].command, sizeof(out[count].command), "%s", s_slots[i].command);
        snprintf(out[count].cwd, sizeof(out[count].cwd), "%s", s_slots[i].cwd);
        out[count].running = s_slots[i].running;
        out[count].is_pty = s_slots[i].is_pty;
        out[count].exit_code = s_slots[i].exit_code;
        out[count].started_at = s_slots[i].started_at;
        out[count].total_output_bytes = s_slots[i].total_output_bytes;
        count++;
    }
    coding_bg_proc_priv_unlock();
    return count;
}

void
coding_bg_proc_stop_all(void)
{
    char   ids[CODING_BG_MAX_PROCS][32];
    size_t n = 0;
    coding_bg_proc_priv_lock();
    for (int i = 0; i < CODING_BG_MAX_PROCS; i++) {
        if (s_slots[i].used) {
            snprintf(ids[n++], 32, "%s", s_slots[i].proc_id);
        }
    }
    coding_bg_proc_priv_unlock();
    for (size_t i = 0; i < n; i++) {
        int ignored = 0;
        (void)coding_bg_proc_stop(ids[i], &ignored, NULL, 0);
    }
}
