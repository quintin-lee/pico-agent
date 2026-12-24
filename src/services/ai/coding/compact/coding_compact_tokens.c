#include "services/ai/coding/compact/coding_compact_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* -------------------------------------------------------------------------- */
/* Internal buffer & UTF-8 helpers                                            */
/* -------------------------------------------------------------------------- */

static void
cbuf_reserve(coding_compact_buf_t* b, size_t extra)
{
    if (!b) {
        return;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) {
        return;
    }
    size_t ncap = b->cap == 0 ? 512 : b->cap * 2;
    while (ncap < need) {
        ncap *= 2;
    }
    char* p = (char*)realloc(b->data, ncap);
    if (!p) {
        return;
    }
    if (b->cap == 0) {
        p[0] = '\0';
    }
    b->data = p;
    b->cap = ncap;
}

void
coding_compact_buf_append_n(coding_compact_buf_t* b, const char* s, size_t n)
{
    if (!b || !s || n == 0) {
        return;
    }
    cbuf_reserve(b, n);
    if (!b->data || b->len + n + 1 > b->cap) {
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void
coding_compact_buf_append(coding_compact_buf_t* b, const char* s)
{
    if (s) {
        coding_compact_buf_append_n(b, s, strlen(s));
    }
}

size_t
coding_compact_utf8_safe_prefix_len(const char* s, size_t max_len)
{
    if (!s) {
        return 0;
    }
    size_t slen = strlen(s);
    size_t take = slen < max_len ? slen : max_len;
    while (take > 0 && take < slen && ((unsigned char)s[take] & 0xC0) == 0x80) {
        take--;
    }
    return take;
}

size_t
coding_compact_utf8_safe_suffix_offset(const char* s, size_t slen, size_t tail_bytes)
{
    if (!s || slen <= tail_bytes) {
        return 0;
    }
    size_t off = slen - tail_bytes;
    while (off < slen && ((unsigned char)s[off] & 0xC0) == 0x80) {
        off++;
    }
    return off;
}


bool
coding_compact_is_summary_text(const char* s)
{
    return s && strncmp(s, "[Compacted conversation summary", 31) == 0;
}

void
coding_compact_sanitize_snippet(const char* src, size_t max_bytes, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!src || !src[0]) {
        return;
    }
    size_t limit = max_bytes < (cap - 1) ? max_bytes : (cap - 1);
    size_t take = coding_compact_utf8_safe_prefix_len(src, limit);
    size_t pos = 0;
    for (size_t i = 0; i < take && pos + 1 < cap; i++) {
        char c = src[i];
        if (c == '\n' || c == '\r' || c == '\t') {
            if (pos > 0 && out[pos - 1] != ' ') {
                out[pos++] = ' ';
            }
        } else {
            out[pos++] = c;
        }
    }
    while (pos > 0 && out[pos - 1] == ' ') {
        pos--;
    }
    out[pos] = '\0';
}

/* -------------------------------------------------------------------------- */
/* Public options / result / string helpers                                   */
/* -------------------------------------------------------------------------- */

void
coding_compact_options_init(coding_compact_options_t* opts)
{
    if (!opts) {
        return;
    }
    memset(opts, 0, sizeof(*opts));
    opts->trigger = CODING_COMPACT_TRIGGER_MANUAL;
    opts->keep_min_messages = 4;
    opts->allow_llm = true;
    opts->run_hooks = true;
}

void
coding_compact_result_free(coding_compact_result_t* res)
{
    if (!res) {
        return;
    }
    free(res->summary);
    res->summary = NULL;
}

const char*
coding_compact_trigger_to_string(coding_compact_trigger_t t)
{
    switch (t) {
    case CODING_COMPACT_TRIGGER_AUTO:
        return "auto";
    case CODING_COMPACT_TRIGGER_MID_TURN:
        return "mid_turn";
    case CODING_COMPACT_TRIGGER_OVERFLOW:
        return "overflow";
    case CODING_COMPACT_TRIGGER_MANUAL:
    default:
        return "manual";
    }
}

const char*
coding_compact_strategy_to_string(coding_compact_strategy_t s)
{
    switch (s) {
    case CODING_COMPACT_STRATEGY_MICRO:
        return "micro";
    case CODING_COMPACT_STRATEGY_LLM:
        return "llm";
    case CODING_COMPACT_STRATEGY_HEURISTIC:
        return "heuristic";
    case CODING_COMPACT_STRATEGY_NONE:
    default:
        return "none";
    }
}

int
coding_compact_model_context_window(const char* model_name)
{
    if (!model_name || !model_name[0]) {
        return 128000;
    }
    const char* slash = strrchr(model_name, '/');
    const char* base = (slash && slash[1]) ? (slash + 1) : model_name;

    if (strcasestr(model_name, "gemini-2.5") != NULL ||
        strcasestr(model_name, "gemini-3") != NULL ||
        strcasestr(model_name, "gemini-1.5") != NULL ||
        strcasestr(model_name, "agnes-2.5") != NULL ||
        strcasestr(model_name, "agnes-3") != NULL ||
        strcasestr(model_name, "gpt-4.1") != NULL) {
        return 1000000;
    }
    if (strcasestr(model_name, "gpt-5") != NULL) {
        return 400000;
    }
    if (strcasestr(model_name, "claude-4") != NULL ||
        strcasestr(model_name, "claude-sonnet-4") != NULL ||
        strcasestr(model_name, "claude-opus-4") != NULL ||
        strcasestr(model_name, "claude-3.7") != NULL ||
        strcasestr(model_name, "claude-3-7") != NULL ||
        strcasestr(model_name, "claude-3.5") != NULL ||
        strcasestr(model_name, "claude-3-5") != NULL ||
        strcasestr(model_name, "claude-3-opus") != NULL ||
        strcasestr(model_name, "claude-3-sonnet") != NULL ||
        strcasestr(model_name, "claude-3-haiku") != NULL) {
        return 200000;
    }
    if ((strncasecmp(base, "o1", 2) == 0 && (base[2] == '\0' || base[2] == '-')) ||
        (strncasecmp(base, "o3", 2) == 0 && (base[2] == '\0' || base[2] == '-')) ||
        (strncasecmp(base, "o4", 2) == 0 && (base[2] == '\0' || base[2] == '-'))) {
        return 200000;
    }
    if (strcasestr(model_name, "gpt-3.5") != NULL) {
        return 16385;
    }
    if (strcasestr(model_name, "gpt-4o") != NULL ||
        strcasestr(model_name, "gpt-4-turbo") != NULL ||
        strcasestr(model_name, "deepseek") != NULL ||
        strcasestr(model_name, "qwen") != NULL ||
        strcasestr(model_name, "glm-4") != NULL ||
        strcasestr(model_name, "kimi") != NULL ||
        strcasestr(model_name, "minimax") != NULL) {
        return 128000;
    }
    return 128000;
}

int
coding_compact_resolve_context_window_for_model(int configured_window, const char* model_name)
{
    const char* env_cw = getenv("PICO_AGENT_CTX_WINDOW");
    if (env_cw && env_cw[0]) {
        long v = atol(env_cw);
        if (v >= 1000 && v <= 10000000) {
            return (int)v;
        }
    }
    if (configured_window >= 4096) {
        return configured_window;
    }
    return coding_compact_model_context_window(model_name);
}

int
coding_compact_resolve_context_window(int configured_window)
{
    return coding_compact_resolve_context_window_for_model(configured_window, NULL);
}

int
coding_compact_resolve_threshold_pct(int configured_pct)
{
    if (configured_pct < 0) {
        return -1;
    }
    if (configured_pct == 0) {
        return 80;
    }
    if (configured_pct < 40) {
        return 40;
    }
    if (configured_pct > 95) {
        return 95;
    }
    return configured_pct;
}

/* -------------------------------------------------------------------------- */
/* Token estimation & tracking                                                */
/* -------------------------------------------------------------------------- */

size_t
coding_compact_estimate_text_tokens(const char* text)
{
    if (!text || !text[0]) {
        return 0;
    }
    size_t ascii = 0;
    size_t mb = 0;
    for (const unsigned char* p = (const unsigned char*)text; *p; p++) {
        if (*p < 0x80) {
            ascii++;
        } else {
            mb++;
        }
    }
    size_t tok = (ascii + 3) / 4 + (mb * 2 + 2) / 3;
    return tok > 0 ? tok : 1;
}

size_t
coding_compact_estimate_json_msg_tokens(const csilk_json_t* msg)
{
    if (!msg || !csilk_json_is_object(msg)) {
        return 0;
    }
    size_t tok = 6; /* role / framing overhead */
    const char* content = csilk_json_get_string(msg, "content");
    if (content && content[0]) {
        tok += coding_compact_estimate_text_tokens(content);
    }
    const char* tcid = csilk_json_get_string(msg, "tool_call_id");
    if (tcid && tcid[0]) {
        tok += coding_compact_estimate_text_tokens(tcid);
    }
    const csilk_json_t* tcs = csilk_json_get_array(msg, "tool_calls");
    if (tcs && csilk_json_is_array(tcs)) {
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn; j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            if (!tc) {
                continue;
            }
            const char* name = csilk_json_get_string(tc, "name");
            const char* args = csilk_json_get_string(tc, "arguments");
            const csilk_json_t* fn = csilk_json_get_object(tc, "function");
            if (fn) {
                if (!name) {
                    name = csilk_json_get_string(fn, "name");
                }
                if (!args) {
                    args = csilk_json_get_string(fn, "arguments");
                }
            }
            if (name) {
                tok += coding_compact_estimate_text_tokens(name);
            }
            if (args) {
                tok += coding_compact_estimate_text_tokens(args);
            }
            tok += 4;
        }
    }
    return tok;
}

size_t
coding_compact_estimate_history_tokens(const csilk_json_t* history)
{
    if (!history || !csilk_json_is_array(history)) {
        return 0;
    }
    size_t total = 0;
    size_t n = csilk_json_array_size(history);
    for (size_t i = 0; i < n; i++) {
        total += coding_compact_estimate_json_msg_tokens(csilk_json_array_get(history, i));
    }
    return total;
}

size_t
coding_compact_estimate_ai_messages_tokens(const csilk_ai_message_t* msgs, size_t mc)
{
    if (!msgs || mc == 0) {
        return 0;
    }
    size_t total = 0;
    for (size_t i = 0; i < mc; i++) {
        total += 6;
        if (msgs[i].content && msgs[i].content[0]) {
            total += coding_compact_estimate_text_tokens(msgs[i].content);
        }
        if (msgs[i].tool_call_id && msgs[i].tool_call_id[0]) {
            total += coding_compact_estimate_text_tokens(msgs[i].tool_call_id);
        }
        for (size_t j = 0; j < msgs[i].tool_call_count; j++) {
            if (msgs[i].tool_calls) {
                if (msgs[i].tool_calls[j].name) {
                    total += coding_compact_estimate_text_tokens(msgs[i].tool_calls[j].name);
                }
                if (msgs[i].tool_calls[j].arguments) {
                    total += coding_compact_estimate_text_tokens(msgs[i].tool_calls[j].arguments);
                }
                total += 4;
            }
        }
    }
    return total;
}

size_t
coding_compact_effective_context_tokens(size_t est_tokens, int last_api_prompt_tokens)
{
    if (last_api_prompt_tokens > 0 && (size_t)last_api_prompt_tokens > est_tokens) {
        return (size_t)last_api_prompt_tokens;
    }
    return est_tokens;
}

int
coding_compact_adjust_prompt_tokens(int old_prompt_tokens, size_t est_before, size_t est_after)
{
    if (old_prompt_tokens <= 0) {
        return 0;
    }
    if (est_after >= est_before) {
        return old_prompt_tokens;
    }
    size_t saved = est_before - est_after;
    size_t adjusted = ((size_t)old_prompt_tokens > saved) ? ((size_t)old_prompt_tokens - saved) : 0;
    if (adjusted < est_after) {
        adjusted = est_after;
    }
    return (adjusted > (size_t)2147483647) ? 2147483647 : (int)adjusted;
}

/* -------------------------------------------------------------------------- */
/* Tier 1: Micro-compaction (older tool outputs)                              */
/* -------------------------------------------------------------------------- */

static char*
make_micro_compact_stub(const char* content, size_t len)
{
    char   preview[220];
    size_t plen = coding_compact_utf8_safe_prefix_len(content, 180);
    memcpy(preview, content, plen);
    preview[plen] = '\0';
    for (size_t k = 0; k < plen; k++) {
        if (preview[k] == '\n' || preview[k] == '\r') {
            preview[k] = ' ';
        }
    }

    char   tail_snip[80] = {0};
    if (len > 480) {
        size_t toff = coding_compact_utf8_safe_suffix_offset(content, len, 64);
        size_t tlen = len - toff;
        if (tlen > 64) {
            tlen = 64;
        }
        memcpy(tail_snip, content + toff, tlen);
        tail_snip[tlen] = '\0';
        for (size_t k = 0; k < tlen; k++) {
            if (tail_snip[k] == '\n' || tail_snip[k] == '\r') {
                tail_snip[k] = ' ';
            }
        }
    }

    size_t cap = 512;
    char*  stub = (char*)malloc(cap);
    if (!stub) {
        return NULL;
    }
    if (tail_snip[0]) {
        snprintf(stub,
                 cap,
                 "[micro-compacted tool output: %zu bytes; head: %s ... tail: %s]",
                 len,
                 preview,
                 tail_snip);
    } else {
        snprintf(stub,
                 cap,
                 "[micro-compacted tool output: %zu bytes; preview: %s...]",
                 len,
                 preview);
    }
    return stub;
}

size_t
coding_compact_micro_ai_messages(csilk_ai_message_t* msgs,
                                 size_t              mc,
                                 size_t              keep_recent_msgs,
                                 size_t              min_bytes_to_prune,
                                 size_t*             out_bytes_saved)
{
    if (out_bytes_saved) {
        *out_bytes_saved = 0;
    }
    if (!msgs || mc == 0 || mc <= keep_recent_msgs) {
        return 0;
    }
    if (min_bytes_to_prune < 256) {
        min_bytes_to_prune = 256;
    }
    size_t prune_end = mc - keep_recent_msgs;
    size_t pruned = 0;
    size_t saved = 0;

    for (size_t i = 0; i < prune_end; i++) {
        if (!msgs[i].role || strcmp(msgs[i].role, "tool") != 0 || !msgs[i].content) {
            continue;
        }
        if (strncmp(msgs[i].content, "[micro-compacted tool output:", 29) == 0) {
            continue;
        }
        size_t len = strlen(msgs[i].content);
        if (len <= min_bytes_to_prune) {
            continue;
        }
        char* stub = make_micro_compact_stub(msgs[i].content, len);
        if (!stub) {
            continue;
        }
        size_t slen = strlen(stub);
        if (slen >= len) {
            free(stub);
            continue;
        }
        free((void*)msgs[i].content);
        msgs[i].content = stub;
        saved += (len - slen);
        pruned++;
    }
    if (out_bytes_saved) {
        *out_bytes_saved = saved;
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

size_t
coding_compact_micro_history(csilk_json_t** history_ptr,
                             size_t         keep_recent_msgs,
                             size_t         min_bytes_to_prune,
                             size_t*        out_bytes_saved)
{
    if (out_bytes_saved) {
        *out_bytes_saved = 0;
    }
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        return 0;
    }
    csilk_json_t* old = *history_ptr;
    size_t        n = csilk_json_array_size(old);
    if (n <= keep_recent_msgs) {
        return 0;
    }
    if (min_bytes_to_prune < 256) {
        min_bytes_to_prune = 256;
    }
    size_t prune_end = n - keep_recent_msgs;
    size_t pruned = 0;
    size_t saved = 0;

    /* First check if anything qualifies so we don't clone needlessly */
    bool any = false;
    for (size_t i = 0; i < prune_end; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         content = m ? csilk_json_get_string(m, "content") : NULL;
        if (role && strcmp(role, "tool") == 0 && content &&
            strncmp(content, "[micro-compacted tool output:", 29) != 0 &&
            strlen(content) > min_bytes_to_prune) {
            any = true;
            break;
        }
    }
    if (!any) {
        return 0;
    }

    csilk_json_t* next = csilk_json_array();
    if (!next) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        if (!m) {
            continue;
        }
        if (i < prune_end) {
            const char* role = csilk_json_get_string(m, "role");
            const char* content = csilk_json_get_string(m, "content");
            if (role && strcmp(role, "tool") == 0 && content &&
                strncmp(content, "[micro-compacted tool output:", 29) != 0) {
                size_t len = strlen(content);
                if (len > min_bytes_to_prune) {
                    char* stub = make_micro_compact_stub(content, len);
                    if (stub && strlen(stub) < len) {
                        csilk_json_t* rep = clone_json_msg_with_content(m, stub);
                        if (rep) {
                            csilk_json_array_append(next, rep);
                            saved += (len - strlen(stub));
                            pruned++;
                            free(stub);
                            continue;
                        }
                    }
                    free(stub);
                }
            }
        }
        csilk_json_t* cp = csilk_json_copy(m);
        if (cp) {
            csilk_json_array_append(next, cp);
        }
    }
    csilk_json_free(old);
    *history_ptr = next;
    if (out_bytes_saved) {
        *out_bytes_saved = saved;
    }
    return pruned;
}

