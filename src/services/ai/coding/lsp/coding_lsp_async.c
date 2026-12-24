#include "services/ai/coding/lsp/coding_lsp_priv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
make_abs_deadline(struct timespec* ts, int add_ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_nsec += (long)add_ms * 1000000L;
    while (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void*
lsp_reader_main(void* arg)
{
    coding_lsp_client_t* c = (coding_lsp_client_t*)arg;
    for (;;) {
        pthread_mutex_lock(&c->state_mu);
        bool stop = c->stop_reader;
        pthread_mutex_unlock(&c->state_mu);
        if (stop) break;

        int status = 0;
        int64_t tick_deadline = coding_lsp_now_ms() + 100;
        csilk_json_t* msg = coding_lsp_read_json_status(c, tick_deadline, NULL, &status, NULL, 0);
        if (!msg) {
            if (status == -2) {
                /* Timeout tick — recheck stop_reader and keep pumping. */
                continue;
            }
            /* EOF or fatal framing error: wake all waiters and exit reader. */
            pthread_mutex_lock(&c->state_mu);
            c->dead = true;
            for (size_t i = 0; i < CODING_LSP_PENDING_CAP; i++) {
                if (c->pending[i].in_use) {
                    c->pending[i].done = true;
                    pthread_cond_signal(&c->pending[i].cv);
                }
            }
            pthread_cond_broadcast(&c->diag_cv);
            pthread_mutex_unlock(&c->state_mu);
            break;
        }

        const char* method = csilk_json_get_string(msg, "method");
        const csilk_json_t* id_node = csilk_json_get(msg, "id");
        if (method) {
            coding_lsp_client_handle_server_message(c, msg, coding_lsp_now_ms() + 1000);
            csilk_json_free(msg);
            continue;
        }

        if (id_node && csilk_json_is_number(id_node)) {
            int64_t rid = csilk_json_as_int64(id_node, -1);
            bool matched = false;
            pthread_mutex_lock(&c->state_mu);
            c->last_used_ms = coding_lsp_now_ms();
            for (size_t i = 0; i < CODING_LSP_PENDING_CAP; i++) {
                if (c->pending[i].in_use && c->pending[i].id == rid) {
                    if (!c->pending[i].cancelled) {
                        c->pending[i].response = msg;
                        c->pending[i].done = true;
                        pthread_cond_signal(&c->pending[i].cv);
                    } else {
                        csilk_json_free(msg);
                    }
                    matched = true;
                    break;
                }
            }
            pthread_mutex_unlock(&c->state_mu);
            if (!matched) csilk_json_free(msg);
            continue;
        }
        csilk_json_free(msg);
    }
    return NULL;
}

int
coding_lsp_async_start(coding_lsp_client_t* c)
{
    if (!c || c->reader_running) return 0;
    for (size_t i = 0; i < CODING_LSP_PENDING_CAP; i++) {
        c->pending[i].in_use = false;
        c->pending[i].done = false;
        c->pending[i].cancelled = false;
        c->pending[i].response = NULL;
        pthread_cond_init(&c->pending[i].cv, NULL);
    }
    c->stop_reader = false;
    if (pthread_create(&c->reader_thread, NULL, lsp_reader_main, c) != 0) {
        for (size_t i = 0; i < CODING_LSP_PENDING_CAP; i++) {
            pthread_cond_destroy(&c->pending[i].cv);
        }
        return -1;
    }
    c->reader_running = true;
    return 0;
}

void
coding_lsp_async_stop(coding_lsp_client_t* c)
{
    if (!c || !c->reader_running) return;
    pthread_mutex_lock(&c->state_mu);
    c->stop_reader = true;
    pthread_cond_broadcast(&c->diag_cv);
    pthread_mutex_unlock(&c->state_mu);
    /* Caller must terminate child / close pipes to wake a blocked read() before or alongside join. */
    pthread_join(c->reader_thread, NULL);
    c->reader_running = false;
    for (size_t i = 0; i < CODING_LSP_PENDING_CAP; i++) {
        csilk_json_free(c->pending[i].response);
        c->pending[i].response = NULL;
        pthread_cond_destroy(&c->pending[i].cv);
    }
}

csilk_json_t*
coding_lsp_async_request(coding_lsp_client_t* c, const char* method, csilk_json_t* params_owned,
                         int timeout_ms, const volatile bool* cancel, char* err, size_t err_cap)
{
    if (!c || !c->reader_running) {
        csilk_json_free(params_owned);
        return NULL;
    }
    int64_t deadline = coding_lsp_now_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
    int slot_idx = -1;
    int64_t req_id = 0;

    pthread_mutex_lock(&c->state_mu);
    if (c->dead) {
        pthread_mutex_unlock(&c->state_mu);
        csilk_json_free(params_owned);
        if (err && err_cap) snprintf(err, err_cap, "lsp server disconnected");
        return NULL;
    }
    for (size_t i = 0; i < CODING_LSP_PENDING_CAP; i++) {
        if (!c->pending[i].in_use) {
            slot_idx = (int)i;
            req_id = ++c->next_id;
            c->pending[i].in_use = true;
            c->pending[i].id = req_id;
            c->pending[i].done = false;
            c->pending[i].cancelled = false;
            c->pending[i].response = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&c->state_mu);
    if (slot_idx < 0) {
        csilk_json_free(params_owned);
        if (err && err_cap) snprintf(err, err_cap, "too many concurrent lsp requests");
        return NULL;
    }

    csilk_json_t* frame = csilk_json_object();
    csilk_json_add_string(frame, "jsonrpc", "2.0");
    csilk_json_add_int(frame, "id", req_id);
    csilk_json_add_string(frame, "method", method);
    csilk_json_add_object(frame, "params", params_owned ? params_owned : csilk_json_object());

    pthread_mutex_lock(&c->write_mu);
    int wrc = coding_lsp_write_json(c, frame, deadline, cancel, err, err_cap);
    pthread_mutex_unlock(&c->write_mu);
    csilk_json_free(frame);

    if (wrc != 0) {
        pthread_mutex_lock(&c->state_mu);
        if (!(cancel && *cancel)) c->dead = true;
        csilk_json_free(c->pending[slot_idx].response);
        c->pending[slot_idx].response = NULL;
        c->pending[slot_idx].in_use = false;
        pthread_mutex_unlock(&c->state_mu);
        return NULL;
    }

    csilk_json_t* result = NULL;
    pthread_mutex_lock(&c->state_mu);
    while (!c->pending[slot_idx].done && !c->dead) {
        if (cancel && *cancel) {
            c->pending[slot_idx].cancelled = true;
            if (err && err_cap) snprintf(err, err_cap, "lsp request cancelled");
            break;
        }
        int64_t rem = deadline - coding_lsp_now_ms();
        if (rem <= 0) {
            c->pending[slot_idx].cancelled = true;
            if (err && err_cap) snprintf(err, err_cap, "lsp request timeout");
            break;
        }
        struct timespec ts;
        make_abs_deadline(&ts, rem > 50 ? 50 : (int)rem);
        (void)pthread_cond_timedwait(&c->pending[slot_idx].cv, &c->state_mu, &ts);
    }
    if (!c->pending[slot_idx].cancelled) {
        result = c->pending[slot_idx].response;
        c->pending[slot_idx].response = NULL;
        if (!result && err && err_cap && !err[0]) {
            snprintf(err, err_cap, "lsp server disconnected");
        }
    } else {
        csilk_json_free(c->pending[slot_idx].response);
        c->pending[slot_idx].response = NULL;
    }
    c->pending[slot_idx].in_use = false;
    c->pending[slot_idx].done = false;
    c->pending[slot_idx].cancelled = false;
    pthread_mutex_unlock(&c->state_mu);
    return result;
}
