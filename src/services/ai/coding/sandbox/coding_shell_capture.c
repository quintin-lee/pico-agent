/**
 * @file coding_shell_capture.c
 * @brief Head/tail output capture with disk spill for oversized shell output.
 *        Extracted from coding_sandbox.c (file-size split): the capture engine
 *        is an independent responsibility from the spawn/poll FSM in
 *        coding_sandbox_run.c.
 */
#include "services/ai/coding/sandbox/coding_sandbox_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CODING_SHELL_INLINE_LIMIT 16384
#define CODING_SHELL_HEAD_KEEP    8192
#define CODING_SHELL_TAIL_KEEP    8192

struct stream_capture {
    char*  head;
    size_t head_len;
    char*  tail;
    size_t tail_len;
    size_t tail_pos;
    size_t total_len;
    bool   truncated;
    int    spill_fd;
    char   spill_path[256];
};

static_assert(sizeof(struct stream_capture) <= STREAM_CAPTURE_ALIGN_SIZE,
              "stream_capture_t must fit the opaque embedder budget");

void
shell_capture_init(stream_capture_t* cap)
{
    memset(cap, 0, sizeof(*cap));
    cap->spill_fd = -1;
}

void
shell_capture_append(stream_capture_t* cap, const char* data, size_t len)
{
    if (!cap || !data || len == 0) {
        return;
    }
    cap->total_len += len;

    if (!cap->truncated && cap->total_len <= CODING_SHELL_INLINE_LIMIT) {
        size_t need = cap->head_len + len + 1;
        char*  nb = (char*)realloc(cap->head, need);
        if (nb) {
            memcpy(nb + cap->head_len, data, len);
            nb[cap->head_len + len] = '\0';
            cap->head = nb;
            cap->head_len += len;
        }
        return;
    }

    if (!cap->truncated) {
        cap->truncated = true;
        snprintf(cap->spill_path, sizeof(cap->spill_path), "/tmp/pico-agent-cmd-XXXXXX");
        cap->spill_fd = mkstemp(cap->spill_path);
        if (cap->spill_fd >= 0 && cap->head && cap->head_len > 0) {
            ssize_t w = write(cap->spill_fd, cap->head, cap->head_len);
            (void)w;
        }
        if (cap->head_len > CODING_SHELL_HEAD_KEEP) {
            cap->head[CODING_SHELL_HEAD_KEEP] = '\0';
            cap->head_len = CODING_SHELL_HEAD_KEEP;
        }
        cap->tail = (char*)calloc(CODING_SHELL_TAIL_KEEP + 1, 1);
    }

    if (cap->spill_fd >= 0) {
        ssize_t w = write(cap->spill_fd, data, len);
        (void)w;
    }

    if (cap->tail) {
        for (size_t i = 0; i < len; i++) {
            cap->tail[cap->tail_pos] = data[i];
            cap->tail_pos = (cap->tail_pos + 1) % CODING_SHELL_TAIL_KEEP;
            if (cap->tail_len < CODING_SHELL_TAIL_KEEP) {
                cap->tail_len++;
            }
        }
    }
}

char*
shell_capture_finalize(stream_capture_t* cap)
{
    if (cap->spill_fd >= 0) {
        close(cap->spill_fd);
        cap->spill_fd = -1;
    }
    if (!cap->truncated) {
        char* out = cap->head ? cap->head : strdup("");
        cap->head = NULL;
        free(cap->tail);
        cap->tail = NULL;
        return out;
    }

    size_t hlen = cap->head ? cap->head_len : 0;
    size_t tlen = cap->tail ? cap->tail_len : 0;
    char   marker[320];
    int    mlen = snprintf(marker,
                        sizeof(marker),
                        "\n... [truncated %zu total bytes; full log: %s] ...\n",
                        cap->total_len,
                        cap->spill_path[0] ? cap->spill_path : "unavailable");
    if (mlen < 0) {
        mlen = 0;
    }
    char* out = (char*)malloc(hlen + (size_t)mlen + tlen + 1);
    if (!out) {
        free(cap->head);
        free(cap->tail);
        return strdup("");
    }
    size_t pos = 0;
    if (hlen > 0) {
        memcpy(out + pos, cap->head, hlen);
        pos += hlen;
    }
    if (mlen > 0) {
        memcpy(out + pos, marker, (size_t)mlen);
        pos += (size_t)mlen;
    }
    if (tlen > 0 && cap->tail) {
        if (tlen < CODING_SHELL_TAIL_KEEP) {
            memcpy(out + pos, cap->tail, tlen);
            pos += tlen;
        } else {
            size_t first = CODING_SHELL_TAIL_KEEP - cap->tail_pos;
            memcpy(out + pos, cap->tail + cap->tail_pos, first);
            pos += first;
            memcpy(out + pos, cap->tail, cap->tail_pos);
            pos += cap->tail_pos;
        }
    }
    out[pos] = '\0';
    free(cap->head);
    free(cap->tail);
    cap->head = NULL;
    cap->tail = NULL;
    return out;
}

char*
shell_capture_spill_path(const stream_capture_t* cap)
{
    if (cap && cap->spill_path[0]) {
        return (char*)cap->spill_path;
    }
    return NULL;
}

bool
shell_capture_was_truncated(const stream_capture_t* cap)
{
    return cap ? cap->truncated : false;
}