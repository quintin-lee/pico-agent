/**
 * @file loop_image_budget.c
 * @brief Outbound image-budget projection (JeikCode image_budget port).
 *
 * pico-agent stores images in history as base64 data URLs inside message
 * text. This module trims the OLDEST `data:<mime>;base64,` payloads from the
 * OUTBOUND message copy only (persisted history / UI rendering untouched) and
 * replaces each trimmed payload with an anti-hallucination placeholder.
 *
 * Policy (JeikCode hysteresis design, text-adapted):
 * - zero rewrite while under both red lines (count + decoded MB);
 * - on breach, one pass down to the 50% low-water mark (no edge flapping);
 * - monotonic oldest-first frontier; the newest image is never trimmed.
 */
#include "services/ai/runtime/loop_image_budget.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIB_DATA_PREFIX "data:"
#define LIB_B64_MARKER ";base64,"

typedef struct {
    size_t msg_idx;
    size_t start;   /* offset of "data:" in content        */
    size_t end;     /* offset just past the base64 payload */
    size_t decoded; /* decoded-byte estimate (b64 * 3 / 4) */
} lib_slot_t;

static size_t
lib_decoded_estimate(const char* b64, size_t b64_len)
{
    /* base64 decoded size ~= 3/4 of the payload, minus padding. */
    size_t pad = 0;
    if (b64_len >= 1 && b64[b64_len - 1] == '=') pad++;
    if (b64_len >= 2 && b64[b64_len - 2] == '=') pad++;
    if (b64_len < pad + 1) {
        return 0;
    }
    return (b64_len - pad) / 4 * 3;
}

/* Find the next data-URL image slot in `content` starting at `from`.
 * Returns true and fills the slot when found. */
static bool
lib_find_slot(const char* content, size_t from, lib_slot_t* out)
{
    if (!content) {
        return false;
    }
    size_t plen = strlen(LIB_DATA_PREFIX);
    size_t mlen = strlen(LIB_B64_MARKER);
    for (size_t i = from; content[i]; i++) {
        if (strncmp(content + i, LIB_DATA_PREFIX, plen) != 0) {
            continue;
        }
        const char* marker = strstr(content + i + plen, LIB_B64_MARKER);
        if (!marker) {
            break; /* no base64 payload after this prefix */
        }
        const char* b64_start = marker + mlen;
        const char* p = b64_start;
        while (*p && *p != ')' && *p != ' ' && *p != '\n' && *p != '"' && *p != '\'' &&
               *p != '<' && *p != '>') {
            p++;
        }
        size_t b64_len = (size_t)(p - b64_start);
        if (b64_len == 0) {
            continue; /* empty payload: not a real image slot */
        }
        out->start = i;
        out->end = (size_t)(p - content);
        out->decoded = lib_decoded_estimate(b64_start, b64_len);
        return true;
    }
    return false;
}

/* Replace the slot's data-URL span with a placeholder (in place, content is
 * rewritten into a fresh heap buffer owned by the caller's message array). */
static char*
lib_trim_slot(const char* content, const lib_slot_t* slot, size_t slot_num)
{
    static const char k_marker[] =
        "[Historical image omitted due to multimodal history budget (image #"
        "%zu). Do NOT guess or fabricate visual details you cannot currently "
        "see; ask the user to re-attach or re-run the image tool if needed.]";
    size_t mlen = strlen(k_marker) + 32;
    char*  marker = (char*)malloc(mlen);
    if (!marker) {
        return NULL;
    }
    snprintf(marker, mlen, k_marker, slot_num);

    size_t pre_len = slot->start;
    size_t post_len = strlen(content) - slot->end;
    size_t mlen2 = strlen(marker);
    size_t total = pre_len + mlen2 + post_len + 1;
    char*  out = (char*)malloc(total);
    if (!out) {
        free(marker);
        return NULL;
    }
    memcpy(out, content, pre_len);
    memcpy(out + pre_len, marker, mlen2);
    memcpy(out + pre_len + mlen2, content + slot->end, post_len + 1);
    free(marker);
    return out;
}

size_t
loop_project_outbound_images(csilk_ai_message_t*    msgs,
                             size_t                 mc,
                             size_t                 max_images,
                             size_t                 max_mb,
                             loop_image_budget_stats_t* stats)
{
    if (stats) {
        memset(stats, 0, sizeof(*stats));
    }
    if (!msgs || mc == 0 || (max_images == 0 && max_mb == 0)) {
        return 0; /* budget disabled: 100% pass-through */
    }

    /* Pass 1: inventory the slots (oldest-first order = array order). */
    size_t cap = 64;
    lib_slot_t* slots = (lib_slot_t*)calloc(cap, sizeof(lib_slot_t));
    if (!slots) {
        return 0;
    }
    size_t n_slots = 0;
    size_t total_bytes = 0;
    for (size_t mi = 0; mi < mc; mi++) {
        if (!msgs[mi].content) {
            continue;
        }
        size_t from = 0;
        lib_slot_t s = {0};
        while (lib_find_slot(msgs[mi].content, from, &s)) {
            if (n_slots == cap) {
                size_t ncap = cap * 2;
                lib_slot_t* grown = (lib_slot_t*)realloc(slots, ncap * sizeof(lib_slot_t));
                if (!grown) {
                    free(slots);
                    return 0;
                }
                slots = grown;
                cap = ncap;
            }
            s.msg_idx = mi;
            slots[n_slots++] = s;
            total_bytes += s.decoded;
            from = s.end;
        }
    }

    if (stats) {
        stats->initial_count = n_slots;
        stats->initial_bytes = total_bytes;
    }
    if (n_slots == 0) {
        free(slots);
        return 0;
    }

    size_t max_bytes = (max_mb > 0) ? max_mb * 1024u * 1024u : (size_t)-1;
    size_t hi_count = (max_images > 0) ? max_images : (size_t)-1;
    bool count_breached = (hi_count != (size_t)-1) && n_slots > hi_count;
    bool bytes_breached = (max_bytes != (size_t)-1) && total_bytes > max_bytes;
    if (!count_breached && !bytes_breached) {
        free(slots);
        return 0; /* under red lines: zero rewrite (prefix-cache friendly) */
    }

    /* 50% low-water targets (one-pass hysteresis). */
    size_t lo_count = count_breached ? ((hi_count / 2) > 0 ? hi_count / 2 : 1) : (size_t)-1;
    size_t lo_bytes = bytes_breached ? ((max_bytes / 2) > 65536 ? max_bytes / 2 : 65536)
                                     : (size_t)-1;

    /* Trim frontier: oldest-first, never touch the newest slot. */
    size_t cur_count = n_slots;
    size_t cur_bytes = total_bytes;
    size_t trimmed = 0;
    size_t trimmed_bytes = 0;
    size_t last_trim_idx = (n_slots > 1) ? n_slots - 2 : 0; /* protect newest */

    for (size_t si = 0; si < n_slots &&
         (cur_count > lo_count || cur_bytes > lo_bytes);
         si++) {
        if (si > last_trim_idx) {
            break; /* newest slot is always kept */
        }
        lib_slot_t* s = &slots[si];
        csilk_ai_message_t* m = &msgs[s->msg_idx];
        if (!m->content) {
            continue;
        }
        char* grown = lib_trim_slot(m->content, s, si + 1);
        if (!grown) {
            continue; /* allocation failure: skip this slot, keep going */
        }
        free((void*)m->content);
        m->content = grown;
        trimmed++;
        trimmed_bytes += s->decoded;
        cur_count--;
        if (cur_bytes >= s->decoded) {
            cur_bytes -= s->decoded;
        } else {
            cur_bytes = 0;
        }
    }

    if (stats) {
        stats->trimmed_count = trimmed;
        stats->trimmed_bytes = trimmed_bytes;
    }
    free(slots);
    return trimmed;
}