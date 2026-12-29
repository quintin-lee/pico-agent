#include "services/ai/coding/compact/coding_compact_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Tier 1: Tool-aware micro-compaction (older tool outputs)                   */
/* -------------------------------------------------------------------------- */

/* Cache-friendly compaction invariant (ported from JeikCode's monotonic stub
 * design): a stub is committed to history and NEVER re-folded. The stub is far
 * below MIN_COLLAPSE_BYTES, and this guard makes re-running a noop, so each
 * compaction rewrites historical bytes at most once — keeping the provider
 * prefix cache stable instead of flipping full<->stub repeatedly. */
#define CODING_COMPACT_MIN_COLLAPSE_BYTES 500
#define CODING_COMPACT_STUB_HEAD_BYTES 80

static bool
is_micro_compacted(const char* content)
{
    return content && strncmp(content, "[micro-compacted tool output:", 29) == 0;
}

/* First real user message index: the sacred floor. System messages and any
 * synthetic prefix before the first real user turn are never rewritten, so the
 * frozen prompt prefix stays byte-stable for the provider cache. `has_text`
 * requires non-empty content so placeholder/synthetic empties are skipped. */
static size_t
sacred_floor_ai(const csilk_ai_message_t* msgs, size_t mc)
{
    for (size_t i = 0; i < mc; i++) {
        if (msgs[i].role && strcmp(msgs[i].role, "user") == 0 && msgs[i].content &&
            msgs[i].content[0] != '\0') {
            return i;
        }
    }
    return 0;
}

static size_t
sacred_floor_json(const csilk_json_t* old, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         content = m ? csilk_json_get_string(m, "content") : NULL;
        if (role && strcmp(role, "user") == 0 && content && content[0] != '\0') {
            return i;
        }
    }
    return 0;
}

static const char*
resolve_tool_name_ai(const csilk_ai_message_t* msgs, size_t idx)
{
    if (!msgs || !msgs[idx].tool_call_id || !msgs[idx].tool_call_id[0]) {
        return NULL;
    }
    const char* tcid = msgs[idx].tool_call_id;
    size_t      floor_idx = (idx > 16) ? (idx - 16) : 0;
    for (size_t k = idx; k > floor_idx; k--) {
        const csilk_ai_message_t* m = &msgs[k - 1];
        if (!m->tool_calls || m->tool_call_count == 0) {
            continue;
        }
        for (size_t j = 0; j < m->tool_call_count; j++) {
            if (m->tool_calls[j].id && strcmp(m->tool_calls[j].id, tcid) == 0 &&
                m->tool_calls[j].name && m->tool_calls[j].name[0]) {
                return m->tool_calls[j].name;
            }
        }
    }
    return NULL;
}

static const char*
resolve_tool_name_json(const csilk_json_t* old, size_t idx)
{
    if (!old) {
        return NULL;
    }
    const csilk_json_t* cur = csilk_json_array_get(old, idx);
    if (cur) {
        const char* direct = csilk_json_get_string(cur, "name");
        if (direct && direct[0]) {
            return direct;
        }
    }
    const char* tcid = cur ? csilk_json_get_string(cur, "tool_call_id") : NULL;
    if (!tcid || !tcid[0]) {
        return NULL;
    }
    size_t floor_idx = (idx > 16) ? (idx - 16) : 0;
    for (size_t k = idx; k > floor_idx; k--) {
        const csilk_json_t* m = csilk_json_array_get(old, k - 1);
        const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
        if (!tcs || !csilk_json_is_array(tcs)) {
            continue;
        }
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn; j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            if (!tc) {
                continue;
            }
            const char* id = csilk_json_get_string(tc, "id");
            if (!id || strcmp(id, tcid) != 0) {
                continue;
            }
            const char* nm = csilk_json_get_string(tc, "name");
            if (!nm) {
                const csilk_json_t* fn = csilk_json_get_object(tc, "function");
                nm = fn ? csilk_json_get_string(fn, "name") : NULL;
            }
            if (nm && nm[0]) {
                return nm;
            }
        }
    }
    return NULL;
}

/* Deterministic, self-contained stub: same (tool, content) always produces the
 * same bytes, so re-running compaction is a byte-identical noop (monotonic).
 * No tail snippet and no JSON-meta inference: those made stub text depend on
 * details that can drift between compaction passes and broke prefix stability.
 * The stub stays far below CODING_COMPACT_MIN_COLLAPSE_BYTES, which is what
 * keeps it from ever being re-folded. */
static char*
make_micro_compact_stub_ex(const char* tool_name, const char* content, size_t len)
{
    char   head[CODING_COMPACT_STUB_HEAD_BYTES * 4 + 8];
    size_t hlen = coding_compact_utf8_safe_prefix_len(content, CODING_COMPACT_STUB_HEAD_BYTES);
    memcpy(head, content, hlen);
    head[hlen] = '\0';
    for (size_t k = 0; k < hlen; k++) {
        if (head[k] == '\n' || head[k] == '\r' || head[k] == '\t') {
            head[k] = ' ';
        }
    }
    /* Drop trailing spaces introduced by the newline flattening. */
    while (hlen > 0 && head[hlen - 1] == ' ') {
        head[--hlen] = '\0';
    }

    const char* tname = (tool_name && tool_name[0]) ? tool_name : "tool";
    char        name_safe[64];
    snprintf(name_safe, sizeof(name_safe), "%.48s", tname);

    int cap = 512 + (int)hlen;
    char* stub = (char*)malloc((size_t)cap);
    if (!stub) {
        return NULL;
    }
    snprintf(stub,
             (size_t)cap,
             "[micro-compacted tool output: %s %zu bytes; head: %s; "
             "full output compacted from history; re-run the original tool if you need every row]",
             name_safe,
             len,
             head);
    return stub;
}

/* Wire-bytes proxy for the net-loss guard: content length only (the AI-message
 * struct carries no other payload fields). Counted BEFORE vs AFTER; commit only
 * when strictly smaller, so a pathological "stub bigger than original" case can
 * never make history grow. */
static size_t
micro_ai_bytes(const csilk_ai_message_t* msgs, size_t mc)
{
    size_t total = 0;
    for (size_t i = 0; i < mc; i++) {
        if (msgs[i].content) {
            total += strlen(msgs[i].content);
        }
    }
    return total;
}

size_t
coding_compact_micro_ai_messages(csilk_ai_message_t* msgs,
                                 size_t              mc,
                                 size_t              keep_recent_msgs,
                                 size_t              min_bytes_to_prune,
                                 size_t*             out_bytes_saved,
                                 size_t*             out_bytes_before,
                                 size_t*             out_bytes_after)
{
    if (out_bytes_saved) {
        *out_bytes_saved = 0;
    }
    if (out_bytes_before) {
        *out_bytes_before = 0;
    }
    if (out_bytes_after) {
        *out_bytes_after = 0;
    }
    if (!msgs || mc == 0 || mc <= keep_recent_msgs) {
        return 0;
    }
    /* Monotonic-collapse invariant: never re-fold anything at or below the
     * minimum collapse size — the stub we produce is always far smaller, so a
     * re-run is a guaranteed noop and historical bytes stay cache-stable. */
    if (min_bytes_to_prune < CODING_COMPACT_MIN_COLLAPSE_BYTES) {
        min_bytes_to_prune = CODING_COMPACT_MIN_COLLAPSE_BYTES;
    }
    size_t prune_end = mc - keep_recent_msgs;
    /* Sacred floor: the frozen prompt prefix (system messages through the first
     * real user turn, index floor_idx) is never rewritten — tool results always
     * live after it, so pruning starts just past the floor. */
    size_t prune_start = sacred_floor_ai(msgs, mc) + 1;
    if (prune_end <= prune_start) {
        return 0;
    }

    /* Compute-then-commit: build candidate stubs first, measure, and only swap
     * in contents when the result is STRICTLY smaller (net-loss guard). */
    size_t bytes_before = micro_ai_bytes(msgs, mc);
    size_t span = prune_end - prune_start;
    char** candidates = (span > 0) ? (char**)calloc(span, sizeof(char*)) : NULL;
    if (span > 0 && !candidates) {
        return 0;
    }
    bool* exempt = coding_compact_active_read_exempt_ai(msgs, mc, prune_start);
    size_t pruned = 0;
    size_t saved = 0;
    for (size_t i = prune_start; i < prune_end; i++) {
        if (exempt && exempt[i]) {
            continue;
        }
        if (!msgs[i].role || strcmp(msgs[i].role, "tool") != 0 || !msgs[i].content) {
            continue;
        }
        if (is_micro_compacted(msgs[i].content)) {
            continue;
        }
        size_t len = strlen(msgs[i].content);
        if (len <= min_bytes_to_prune) {
            continue;
        }
        const char* tname = resolve_tool_name_ai(msgs, i);
        char*       stub = make_micro_compact_stub_ex(tname, msgs[i].content, len);
        if (!stub) {
            continue;
        }
        size_t slen = strlen(stub);
        if (slen >= len) {
            free(stub);
            continue;
        }
        candidates[i - prune_start] = stub;
        saved += (len - slen);
        pruned++;
    }

    /* Net-loss guard: every candidate is strictly smaller than its original
     * (slen < len enforced above), so any pruned message guarantees a strict
     * reduction; guard anyway to keep the commit rule explicit. */
    size_t bytes_after = bytes_before - saved;
    bool   commit = (pruned > 0 && bytes_after < bytes_before);
    if (commit) {
        for (size_t i = prune_start; i < prune_end; i++) {
            if (!candidates[i - prune_start]) {
                continue;
            }
            free((void*)msgs[i].content);
            msgs[i].content = candidates[i - prune_start];
        }
    } else {
        for (size_t i = 0; i < span; i++) {
            free(candidates[i]);
        }
        pruned = 0;
        saved = 0;
        bytes_after = bytes_before;
    }
    free(exempt);
    free(candidates);

    if (out_bytes_saved) {
        *out_bytes_saved = saved;
    }
    if (out_bytes_before) {
        *out_bytes_before = bytes_before;
    }
    if (out_bytes_after) {
        *out_bytes_after = bytes_after;
    }
    return pruned;
}

static csilk_json_t*
clone_json_msg_with_content(const csilk_json_t* src, const char* new_content)
{
    csilk_json_t* dst = csilk_json_object();
    if (!dst) {
        return NULL;
    }
    const char* role = csilk_json_get_string(src, "role");
    csilk_json_add_string(dst, "role", role ? role : "tool");
    csilk_json_add_string(dst, "content", new_content ? new_content : "");
    const char* tcid = csilk_json_get_string(src, "tool_call_id");
    if (tcid) {
        csilk_json_add_string(dst, "tool_call_id", tcid);
    }
    const char* name = csilk_json_get_string(src, "name");
    if (name) {
        csilk_json_add_string(dst, "name", name);
    }
    return dst;
}

/* Wire-bytes proxy for the JSON-history net-loss guard: string content length. */
static size_t
micro_json_content_bytes(const csilk_json_t* m)
{
    const char* c = m ? csilk_json_get_string(m, "content") : NULL;
    return c ? strlen(c) : 0;
}

size_t
coding_compact_micro_history(csilk_json_t** history_ptr,
                             size_t         keep_recent_msgs,
                             size_t         min_bytes_to_prune,
                             size_t*        out_bytes_saved,
                             size_t*        out_bytes_before,
                             size_t*        out_bytes_after)
{
    if (out_bytes_saved) {
        *out_bytes_saved = 0;
    }
    if (out_bytes_before) {
        *out_bytes_before = 0;
    }
    if (out_bytes_after) {
        *out_bytes_after = 0;
    }
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        return 0;
    }
    csilk_json_t* old = *history_ptr;
    size_t        n = csilk_json_array_size(old);
    if (n <= keep_recent_msgs) {
        return 0;
    }
    /* Monotonic-collapse invariant (see coding_compact_micro_ai_messages). */
    if (min_bytes_to_prune < CODING_COMPACT_MIN_COLLAPSE_BYTES) {
        min_bytes_to_prune = CODING_COMPACT_MIN_COLLAPSE_BYTES;
    }
    size_t prune_end = n - keep_recent_msgs;
    /* Sacred floor: the frozen prompt prefix (system messages through the first
     * real user turn) is never rewritten; tool results always live after it. */
    size_t prune_start = sacred_floor_json(old, n) + 1;
    if (prune_end <= prune_start) {
        return 0;
    }
    size_t pruned = 0;
    size_t saved = 0;

    bool any = false;
    for (size_t i = prune_start; i < prune_end; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         content = m ? csilk_json_get_string(m, "content") : NULL;
        if (role && strcmp(role, "tool") == 0 && content && !is_micro_compacted(content) &&
            strlen(content) > min_bytes_to_prune) {
            any = true;
            break;
        }
    }
    if (!any) {
        return 0;
    }
    bool* exempt = coding_compact_active_read_exempt_json(old, n, prune_start);

    /* Compute-then-commit: build the candidate array fully, measure the wire
     * bytes, and only swap it in when STRICTLY smaller (net-loss guard). On
     * refusal the original history stays byte-identical. */
    size_t bytes_before = 0;
    for (size_t i = 0; i < n; i++) {
        bytes_before += micro_json_content_bytes(csilk_json_array_get(old, i));
    }

    csilk_json_t* next = csilk_json_array();
    if (!next) {
        free(exempt);
        return 0;
    }
    size_t candidate_bytes = 0;
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        if (!m) {
            continue;
        }
        size_t mbytes = micro_json_content_bytes(m);
        bool   rewritten = false;
        if (i >= prune_start && i < prune_end && !(exempt && exempt[i])) {
            const char* role = csilk_json_get_string(m, "role");
            const char* content = csilk_json_get_string(m, "content");
            if (role && strcmp(role, "tool") == 0 && content && !is_micro_compacted(content)) {
                size_t len = strlen(content);
                if (len > min_bytes_to_prune) {
                    const char* tname = resolve_tool_name_json(old, i);
                    char*       stub = make_micro_compact_stub_ex(tname, content, len);
                    if (stub && strlen(stub) < len) {
                        csilk_json_t* rep = clone_json_msg_with_content(m, stub);
                        if (rep) {
                            csilk_json_array_append(next, rep);
                            saved += (len - strlen(stub));
                            candidate_bytes += strlen(stub);
                            pruned++;
                            rewritten = true;
                        }
                    }
                    free(stub);
                }
            }
        }
        if (!rewritten) {
            csilk_json_t* cp = csilk_json_copy(m);
            if (cp) {
                csilk_json_array_append(next, cp);
                candidate_bytes += mbytes;
            }
        }
    }

    free(exempt);
    if (pruned == 0 || candidate_bytes >= bytes_before) {
        /* REFUSE: history stays byte-identical; drop the candidate. */
        csilk_json_free(next);
        if (out_bytes_before) {
            *out_bytes_before = bytes_before;
        }
        if (out_bytes_after) {
            *out_bytes_after = bytes_before;
        }
        return 0;
    }

    csilk_json_free(old);
    *history_ptr = next;
    if (out_bytes_saved) {
        *out_bytes_saved = saved;
    }
    if (out_bytes_before) {
        *out_bytes_before = bytes_before;
    }
    if (out_bytes_after) {
        *out_bytes_after = candidate_bytes;
    }
    return pruned;
}
