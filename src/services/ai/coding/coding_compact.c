#include "services/ai/coding/coding_compact.h"
#include "services/ai/coding/coding_hooks.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* -------------------------------------------------------------------------- */
/* Internal buffer & UTF-8 helpers                                            */
/* -------------------------------------------------------------------------- */

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} cbuf_t;

static void
cbuf_reserve(cbuf_t* b, size_t extra)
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

static void
cbuf_append_n(cbuf_t* b, const char* s, size_t n)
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

static void
cbuf_append(cbuf_t* b, const char* s)
{
    if (s) {
        cbuf_append_n(b, s, strlen(s));
    }
}

static size_t
utf8_safe_prefix_len(const char* s, size_t max_len)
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

static size_t
utf8_safe_suffix_offset(const char* s, size_t slen, size_t tail_bytes)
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

static const char*
compact_role_literal(const char* r)
{
    if (!r) {
        return "user";
    }
    if (strcmp(r, "system") == 0) {
        return "system";
    }
    if (strcmp(r, "assistant") == 0) {
        return "assistant";
    }
    if (strcmp(r, "tool") == 0) {
        return "tool";
    }
    return "user";
}

static bool
is_compact_summary_text(const char* s)
{
    return s && strncmp(s, "[Compacted conversation summary", 31) == 0;
}

static void
sanitize_snippet(const char* src, size_t max_bytes, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!src || !src[0]) {
        return;
    }
    size_t limit = max_bytes < (cap - 1) ? max_bytes : (cap - 1);
    size_t take = utf8_safe_prefix_len(src, limit);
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
    size_t plen = utf8_safe_prefix_len(content, 180);
    memcpy(preview, content, plen);
    preview[plen] = '\0';
    for (size_t k = 0; k < plen; k++) {
        if (preview[k] == '\n' || preview[k] == '\r') {
            preview[k] = ' ';
        }
    }

    char   tail_snip[80] = {0};
    if (len > 480) {
        size_t toff = utf8_safe_suffix_offset(content, len, 64);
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

/* -------------------------------------------------------------------------- */
/* Touched files extraction                                                   */
/* -------------------------------------------------------------------------- */

#define MAX_TOUCHED_FILES 24

typedef struct {
    char   paths[MAX_TOUCHED_FILES][256];
    size_t count;
} touched_files_t;

static void
touched_files_add(touched_files_t* tf, const char* path)
{
    if (!tf || !path || !path[0] || tf->count >= MAX_TOUCHED_FILES) {
        return;
    }
    while (*path == ' ' || *path == '\t' || *path == '\n' || *path == '\r') {
        path++;
    }
    if (!path[0]) {
        return;
    }
    size_t len = strlen(path);
    while (len > 0 && (path[len - 1] == ' ' || path[len - 1] == '\t' || path[len - 1] == ',' ||
                       path[len - 1] == '\n' || path[len - 1] == '\r')) {
        len--;
    }
    if (len == 0 || len >= 256) {
        return;
    }
    char clean[256];
    memcpy(clean, path, len);
    clean[len] = '\0';
    for (size_t i = 0; i < tf->count; i++) {
        if (strcmp(tf->paths[i], clean) == 0) {
            return;
        }
    }
    snprintf(tf->paths[tf->count++], 256, "%s", clean);
}

static void
touched_files_add_list(touched_files_t* tf, const char* csv_or_lines)
{
    if (!tf || !csv_or_lines || !csv_or_lines[0]) {
        return;
    }
    const char* p = csv_or_lines;
    while (*p && tf->count < MAX_TOUCHED_FILES) {
        while (*p == ',' || *p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* start = p;
        while (*p && *p != ',' && *p != '\n' && *p != '\r') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len > 0 && len < 256) {
            char tmp[256];
            memcpy(tmp, start, len);
            tmp[len] = '\0';
            touched_files_add(tf, tmp);
        }
    }
}

static void
extract_files_from_tool_call(touched_files_t* tf, const char* name, const char* args_json)
{
    if (!tf || !name || !args_json || !args_json[0]) {
        return;
    }
    bool is_patch = (strcmp(name, "apply_patch") == 0);
    bool is_file = (strcmp(name, "read_file") == 0 || strcmp(name, "write_file") == 0 ||
                    strcmp(name, "edit_file") == 0);
    if (!is_patch && !is_file) {
        return;
    }
    csilk_json_t* obj = csilk_json_parse(args_json);
    if (obj && csilk_json_is_object(obj)) {
        const char* p = csilk_json_get_string(obj, "path");
        if (!p) {
            p = csilk_json_get_string(obj, "file_path");
        }
        if (p && p[0]) {
            touched_files_add(tf, p);
        }
        if (is_patch) {
            const char* patch = csilk_json_get_string(obj, "patch");
            if (patch) {
                const char* cur = patch;
                while ((cur = strstr(cur, "*** ")) != NULL) {
                    const char* fp = NULL;
                    if (strncmp(cur, "*** Update File: ", 17) == 0) {
                        fp = cur + 17;
                    } else if (strncmp(cur, "*** Add File: ", 14) == 0) {
                        fp = cur + 14;
                    } else if (strncmp(cur, "*** Delete File: ", 17) == 0) {
                        fp = cur + 17;
                    }
                    if (fp) {
                        const char* nl = strpbrk(fp, "\r\n");
                        size_t      flen = nl ? (size_t)(nl - fp) : strlen(fp);
                        if (flen > 0 && flen < 256) {
                            char tmp[256];
                            memcpy(tmp, fp, flen);
                            tmp[flen] = '\0';
                            touched_files_add(tf, tmp);
                        }
                    }
                    cur += 4;
                }
            }
        }
    }
    csilk_json_free(obj);
}

static void
collect_touched_files_json(touched_files_t*    tf,
                           const csilk_json_t* old,
                           size_t              start,
                           size_t              end,
                           const char*         extra_summary)
{
    memset(tf, 0, sizeof(*tf));
    touched_files_add_list(tf, extra_summary);
    for (size_t i = start; i < end && tf->count < MAX_TOUCHED_FILES; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
        if (!tcs || !csilk_json_is_array(tcs)) {
            continue;
        }
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn && tf->count < MAX_TOUCHED_FILES; j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            if (!tc) {
                continue;
            }
            const char*         name = csilk_json_get_string(tc, "name");
            const char*         args = csilk_json_get_string(tc, "arguments");
            const csilk_json_t* fn = csilk_json_get_object(tc, "function");
            if (fn) {
                if (!name) {
                    name = csilk_json_get_string(fn, "name");
                }
                if (!args) {
                    args = csilk_json_get_string(fn, "arguments");
                }
            }
            extract_files_from_tool_call(tf, name, args);
        }
    }
}

static void
collect_touched_files_ai(touched_files_t*          tf,
                         const csilk_ai_message_t* msgs,
                         size_t                    start,
                         size_t                    end,
                         const char*               extra_summary)
{
    memset(tf, 0, sizeof(*tf));
    touched_files_add_list(tf, extra_summary);
    for (size_t i = start; i < end && tf->count < MAX_TOUCHED_FILES; i++) {
        if (!msgs[i].tool_calls) {
            continue;
        }
        for (size_t j = 0; j < msgs[i].tool_call_count && tf->count < MAX_TOUCHED_FILES; j++) {
            extract_files_from_tool_call(
                tf, msgs[i].tool_calls[j].name, msgs[i].tool_calls[j].arguments);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Safe split-point calculation (protects assistant.tool_calls + tool pairs)  */
/* -------------------------------------------------------------------------- */

static bool
json_msg_is_role(const csilk_json_t* m, const char* role)
{
    const char* r = m ? csilk_json_get_string(m, "role") : NULL;
    return r && strcmp(r, role) == 0;
}

static bool
json_msg_has_tool_calls(const csilk_json_t* m)
{
    const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
    return tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0;
}

static size_t
compute_split_end_generic(size_t                          n,
                          size_t                          sys_end,
                          size_t                          tokens_before,
                          const coding_compact_options_t* opts,
                          bool (*is_tool_fn)(const void* ctx, size_t idx),
                          bool (*has_tcs_fn)(const void* ctx, size_t idx),
                          size_t (*tok_fn)(const void* ctx, size_t idx),
                          const void* ctx)
{
    if (n <= sys_end) {
        return sys_end;
    }
    size_t non_sys = n - sys_end;
    int    ctx_win = coding_compact_resolve_context_window(opts ? opts->context_window : 0);
    size_t keep_budget = (opts && opts->keep_recent_tokens > 0)
                             ? opts->keep_recent_tokens
                             : ((size_t)ctx_win / 6 < 16000 ? (size_t)ctx_win / 6 : 16000);
    size_t keep_min = (opts && opts->keep_min_messages > 0) ? opts->keep_min_messages : 4;
    coding_compact_trigger_t trigger = opts ? opts->trigger : CODING_COMPACT_TRIGGER_MANUAL;

    if (non_sys <= keep_min) {
        if (trigger == CODING_COMPACT_TRIGGER_OVERFLOW && non_sys >= 2) {
            keep_min = 1;
        } else if (trigger == CODING_COMPACT_TRIGGER_MANUAL && non_sys >= 2 &&
                   tokens_before > keep_budget) {
            keep_min = 1;
        } else {
            return sys_end; /* no-op */
        }
    }

    /* Walk backwards keeping at least keep_min messages while fitting keep_budget */
    size_t kept_msgs = 0;
    size_t kept_tok = 0;
    size_t split = n;
    if (tokens_before <= keep_budget && non_sys > keep_min) {
        split = n - keep_min;
        kept_msgs = keep_min;
        for (size_t idx = split; idx < n; idx++) {
            kept_tok += tok_fn(ctx, idx);
        }
    } else {
        for (size_t idx = n; idx > sys_end; idx--) {
            size_t mt = tok_fn(ctx, idx - 1);
            if (kept_msgs < keep_min) {
                kept_tok += mt;
                kept_msgs++;
                split = idx - 1;
                continue;
            }
            if (kept_tok + mt > keep_budget) {
                break;
            }
            kept_tok += mt;
            kept_msgs++;
            split = idx - 1;
        }
        if (split <= sys_end && non_sys > keep_min) {
            split = n - keep_min;
            kept_msgs = keep_min;
            kept_tok = 0;
            for (size_t idx = split; idx < n; idx++) {
                kept_tok += tok_fn(ctx, idx);
            }
        }
    }

    /* If even the minimum tail exceeds 2x keep_budget, shrink tail down to 2 (or 1 on overflow) */
    size_t hard_min = (trigger == CODING_COMPACT_TRIGGER_OVERFLOW) ? 1 : 2;
    while (kept_msgs > hard_min && kept_tok > keep_budget * 2 && split < n) {
        kept_tok -= tok_fn(ctx, split);
        split++;
        kept_msgs--;
    }

    /* CRITICAL: never split inside an assistant(tool_calls) + tool reply group */
    while (split < n && is_tool_fn(ctx, split)) {
        split++;
    }
    if (split >= n) {
        /* Try stepping back before the parent assistant(tool_calls) of the last tool group */
        split = n;
        while (split > sys_end && is_tool_fn(ctx, split - 1)) {
            split--;
        }
        if (split > sys_end && has_tcs_fn(ctx, split - 1)) {
            split--;
        }
    }
    /* If the message right before split is assistant(tool_calls) and split has matching tool */
    if (split > sys_end && has_tcs_fn(ctx, split - 1) && split < n && is_tool_fn(ctx, split)) {
        while (split < n && is_tool_fn(ctx, split)) {
            split++;
        }
    }
    /* Final safety: do not leave a dangling assistant(tool_calls) immediately before split */
    if (split <= sys_end) {
        return sys_end;
    }
    return split;
}

static bool
json_is_tool_cb(const void* ctx, size_t idx)
{
    return json_msg_is_role(csilk_json_array_get((const csilk_json_t*)ctx, idx), "tool");
}

static bool
json_has_tcs_cb(const void* ctx, size_t idx)
{
    return json_msg_has_tool_calls(csilk_json_array_get((const csilk_json_t*)ctx, idx));
}

static size_t
json_tok_cb(const void* ctx, size_t idx)
{
    return coding_compact_estimate_json_msg_tokens(csilk_json_array_get((const csilk_json_t*)ctx, idx));
}

static bool
ai_is_tool_cb(const void* ctx, size_t idx)
{
    const csilk_ai_message_t* msgs = (const csilk_ai_message_t*)ctx;
    return msgs[idx].role && strcmp(msgs[idx].role, "tool") == 0;
}

static bool
ai_has_tcs_cb(const void* ctx, size_t idx)
{
    const csilk_ai_message_t* msgs = (const csilk_ai_message_t*)ctx;
    return msgs[idx].tool_call_count > 0;
}

static size_t
ai_tok_cb(const void* ctx, size_t idx)
{
    const csilk_ai_message_t* msgs = (const csilk_ai_message_t*)ctx;
    return coding_compact_estimate_ai_messages_tokens(&msgs[idx], 1);
}

/* -------------------------------------------------------------------------- */
/* Transcript builder, LLM summarizer & structured heuristic fallback         */
/* -------------------------------------------------------------------------- */

static void
append_clamped_message_text(cbuf_t* buf, const char* content, size_t per_msg_cap)
{
    if (!content || !content[0]) {
        return;
    }
    size_t len = strlen(content);
    if (len <= per_msg_cap) {
        cbuf_append_n(buf, content, len);
        return;
    }
    size_t head_len = utf8_safe_prefix_len(content, (per_msg_cap * 3) / 4);
    size_t tail_budget = per_msg_cap / 5;
    size_t tail_off = utf8_safe_suffix_offset(content, len, tail_budget);
    if (tail_off <= head_len) {
        cbuf_append_n(buf, content, utf8_safe_prefix_len(content, per_msg_cap));
        cbuf_append(buf, " ...(truncated)");
        return;
    }
    cbuf_append_n(buf, content, head_len);
    char marker[96];
    snprintf(marker, sizeof(marker), "\n... [%zu bytes omitted] ...\n", tail_off - head_len);
    cbuf_append(buf, marker);
    cbuf_append_n(buf, content + tail_off, len - tail_off);
}

static void
append_prompt_context_blocks(cbuf_t*                         prompt,
                             const coding_compact_options_t* opts,
                             const touched_files_t*          tf,
                             bool                            has_prior_summary)
{
    if (has_prior_summary) {
        cbuf_append(prompt,
                    "Note: The transcript starts with a previous compacted summary. "
                    "Preserve and merge all still-relevant facts, decisions, files, and open items "
                    "from that prior summary into the new unified summary.\n\n");
    }
    if (opts && opts->focus && opts->focus[0]) {
        cbuf_append(prompt, "Focus especially on: ");
        cbuf_append(prompt, opts->focus);
        cbuf_append(prompt, "\n\n");
    }
    if (opts && opts->active_plan_json && opts->active_plan_json[0]) {
        cbuf_append(prompt, "Active Plan JSON (preserve pending/in_progress items):\n");
        append_clamped_message_text(prompt, opts->active_plan_json, 2048);
        cbuf_append(prompt, "\n\n");
    }
    if (tf && tf->count > 0) {
        cbuf_append(prompt, "Files Referenced/Modified:\n");
        for (size_t i = 0; i < tf->count; i++) {
            cbuf_append(prompt, "- ");
            cbuf_append(prompt, tf->paths[i]);
            cbuf_append(prompt, "\n");
        }
        cbuf_append(prompt, "\n");
    }
}

static char*
extract_xml_summary_block(const char* raw)
{
    if (!raw || !raw[0]) {
        return NULL;
    }
    const char* s_open = strstr(raw, "<summary>");
    if (s_open) {
        s_open += 9;
        while (*s_open == '\n' || *s_open == '\r' || *s_open == ' ' || *s_open == '\t') {
            s_open++;
        }
        const char* s_close = strstr(s_open, "</summary>");
        size_t      len = s_close ? (size_t)(s_close - s_open) : strlen(s_open);
        while (len > 0 && (s_open[len - 1] == '\n' || s_open[len - 1] == '\r' ||
                           s_open[len - 1] == ' ' || s_open[len - 1] == '\t')) {
            len--;
        }
        if (len > 0) {
            char* out = (char*)malloc(len + 1);
            if (out) {
                memcpy(out, s_open, len);
                out[len] = '\0';
                return out;
            }
        }
    }

    /* Fallback: strip <analysis>...</analysis> block if present */
    const char* a_close = strstr(raw, "</analysis>");
    const char* start = a_close ? (a_close + 11) : raw;
    while (*start == '\n' || *start == '\r' || *start == ' ' || *start == '\t') {
        start++;
    }
    size_t len = strlen(start);
    while (len > 0 && (start[len - 1] == '\n' || start[len - 1] == '\r' ||
                       start[len - 1] == ' ' || start[len - 1] == '\t')) {
        len--;
    }
    if (len == 0) {
        return NULL;
    }
    char* out = (char*)malloc(len + 1);
    if (out) {
        memcpy(out, start, len);
        out[len] = '\0';
    }
    return out;
}

static char*
run_llm_compaction_summary(const char*                     transcript,
                           const coding_compact_options_t* opts)
{
    if (!transcript || !transcript[0]) {
        return NULL;
    }
    if (opts && opts->cancel_token && *(opts->cancel_token)) {
        return NULL;
    }

    static const char* k_sys =
        "You are a precise software engineering context compactor. "
        "Condense the provided conversation transcript into a factual, self-contained handoff summary "
        "so work can continue seamlessly without losing requirements, constraints, file changes, or errors.\n"
        "Output the summary inside <summary>...</summary> tags using these exact Markdown sections:\n"
        "## Primary Request & User Intent\n"
        "## Key Decisions & Constraints\n"
        "## Files & Code Changes\n"
        "## Errors, Fixes & Verification\n"
        "## Active Plan & Pending Tasks\n"
        "## Current State & Next Step\n"
        "Do not invent facts. Keep exact file paths, function names, commands, and error messages.";

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.disable_tools = true;
    rctx.disable_stream = true;
    rctx.has_max_retries = true;
    rctx.max_retries = 1;
    rctx.enable_coding_tools = false;
    rctx.limits.max_iterations = 1;
    rctx.max_tokens = 4096;
    rctx.cancel_token = opts ? opts->cancel_token : NULL;
    if (opts && opts->provider && opts->provider[0]) {
        snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", opts->provider);
    }
    if (opts && opts->model && opts->model[0]) {
        snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", opts->model);
    }
    csilk_json_t* sys_m = csilk_json_object();
    csilk_json_add_string(sys_m, "role", "system");
    csilk_json_add_string(sys_m, "content", k_sys);
    csilk_json_array_append(rctx.messages, sys_m);

    csilk_json_t* usr_m = csilk_json_object();
    csilk_json_add_string(usr_m, "role", "user");
    csilk_json_add_string(usr_m, "content", transcript);
    csilk_json_array_append(rctx.messages, usr_m);

    ai_runtime_result_t res = ai_runtime_execute(NULL, &rctx, NULL);
    char*               final_summary = NULL;
    if (res.status.code == AI_RUNTIME_ERR_OK && res.final_content && res.final_content[0]) {
        char* body = extract_xml_summary_block(res.final_content);
        if (body && body[0]) {
            const char* focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;
            cbuf_t      sb = {0};
            cbuf_append(&sb, "[Compacted conversation summary (LLM)");
            if (focus) {
                cbuf_append(&sb, "; focus: ");
                cbuf_append(&sb, focus);
            }
            cbuf_append(&sb, "]\n");
            cbuf_append(&sb, body);
            final_summary = sb.data;
        }
        free(body);
    }
    free(res.final_content);
    ai_runtime_context_free(&rctx);
    return final_summary;
}

static void
append_plan_digest(cbuf_t* sb, const char* active_plan_json)
{
    if (!active_plan_json || !active_plan_json[0]) {
        return;
    }
    csilk_json_t* parsed = csilk_json_parse(active_plan_json);
    if (!parsed || !csilk_json_is_object(parsed)) {
        csilk_json_free(parsed);
        return;
    }
    const csilk_json_t* steps = csilk_json_get_array(parsed, "plan");
    if (steps && csilk_json_is_array(steps) && csilk_json_array_size(steps) > 0) {
        cbuf_append(sb, "\n### Active Plan\n");
        size_t sn = csilk_json_array_size(steps);
        for (size_t i = 0; i < sn && i < 16; i++) {
            const csilk_json_t* it = csilk_json_array_get(steps, i);
            const char*         step = it ? csilk_json_get_string(it, "step") : NULL;
            const char*         st = it ? csilk_json_get_string(it, "status") : NULL;
            if (!step || !step[0]) {
                continue;
            }
            const char* mark = (st && strcmp(st, "completed") == 0)
                                   ? "[x]"
                                   : ((st && strcmp(st, "in_progress") == 0) ? "[>]" : "[ ]");
            cbuf_append(sb, "- ");
            cbuf_append(sb, mark);
            cbuf_append(sb, " ");
            cbuf_append(sb, step);
            cbuf_append(sb, "\n");
        }
    }
    csilk_json_free(parsed);
}

static char*
build_heuristic_summary_json(const csilk_json_t*             old,
                             size_t                          sys_end,
                             size_t                          summarize_end,
                             const coding_compact_options_t* opts,
                             const touched_files_t*          tf)
{
    const size_t k_max_bytes = 12288;
    size_t       condensed = summarize_end - sys_end;
    const char*  focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;

    cbuf_t sb = {0};
    char   hdr[512];
    snprintf(hdr,
             sizeof(hdr),
             "[Compacted conversation summary: %zu earlier messages condensed%s%s]\n",
             condensed,
             focus ? "; focus: " : "",
             focus ? focus : "");
    cbuf_append(&sb, hdr);

    if (opts && opts->active_plan_json && opts->active_plan_json[0]) {
        append_plan_digest(&sb, opts->active_plan_json);
    }
    if (tf && tf->count > 0) {
        cbuf_append(&sb, "\n### Touched Files\n");
        for (size_t i = 0; i < tf->count; i++) {
            cbuf_append(&sb, "- ");
            cbuf_append(&sb, tf->paths[i]);
            cbuf_append(&sb, "\n");
        }
    }
    cbuf_append(&sb, "\n### Earlier Messages Digest\n");
    for (size_t i = sys_end; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : "msg";
        const char*         content = m ? csilk_json_get_string(m, "content") : "";
        if (content && content[0]) {
            char snip[180];
            sanitize_snippet(content, 150, snip, sizeof(snip));
            if (snip[0]) {
                cbuf_append(&sb, "- ");
                cbuf_append(&sb, role ? role : "msg");
                cbuf_append(&sb, ": ");
                cbuf_append(&sb, snip);
                if (strlen(content) > 150) {
                    cbuf_append(&sb, "...");
                }
                cbuf_append(&sb, "\n");
            }
        } else if (m) {
            const csilk_json_t* tcs = csilk_json_get_array(m, "tool_calls");
            if (tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0) {
                cbuf_append(&sb, "- assistant tool_calls: ");
                size_t tn = csilk_json_array_size(tcs);
                for (size_t j = 0; j < tn && j < 6; j++) {
                    const csilk_json_t* tc = csilk_json_array_get(tcs, j);
                    const char*         nm = tc ? csilk_json_get_string(tc, "name") : NULL;
                    if (!nm && tc) {
                        const csilk_json_t* fn = csilk_json_get_object(tc, "function");
                        nm = fn ? csilk_json_get_string(fn, "name") : NULL;
                    }
                    if (j > 0) {
                        cbuf_append(&sb, ", ");
                    }
                    cbuf_append(&sb, nm ? nm : "tool");
                }
                cbuf_append(&sb, "\n");
            }
        }
    }
    return sb.data;
}

static char*
build_heuristic_summary_ai(const csilk_ai_message_t*       msgs,
                           size_t                          sys_end,
                           size_t                          summarize_end,
                           const coding_compact_options_t* opts,
                           const touched_files_t*          tf)
{
    const size_t k_max_bytes = 12288;
    size_t       condensed = summarize_end - sys_end;
    const char*  focus = (opts && opts->focus && opts->focus[0]) ? opts->focus : NULL;

    cbuf_t sb = {0};
    char   hdr[512];
    snprintf(hdr,
             sizeof(hdr),
             "[Compacted conversation summary: %zu earlier messages condensed%s%s]\n",
             condensed,
             focus ? "; focus: " : "",
             focus ? focus : "");
    cbuf_append(&sb, hdr);

    if (opts && opts->active_plan_json && opts->active_plan_json[0]) {
        append_plan_digest(&sb, opts->active_plan_json);
    }
    if (tf && tf->count > 0) {
        cbuf_append(&sb, "\n### Touched Files\n");
        for (size_t i = 0; i < tf->count; i++) {
            cbuf_append(&sb, "- ");
            cbuf_append(&sb, tf->paths[i]);
            cbuf_append(&sb, "\n");
        }
    }
    cbuf_append(&sb, "\n### Earlier Messages Digest\n");
    for (size_t i = sys_end; i < summarize_end && sb.len + 220 < k_max_bytes; i++) {
        const char* role = msgs[i].role ? msgs[i].role : "msg";
        if (msgs[i].content && msgs[i].content[0]) {
            char snip[180];
            sanitize_snippet(msgs[i].content, 150, snip, sizeof(snip));
            if (snip[0]) {
                cbuf_append(&sb, "- ");
                cbuf_append(&sb, role);
                cbuf_append(&sb, ": ");
                cbuf_append(&sb, snip);
                if (strlen(msgs[i].content) > 150) {
                    cbuf_append(&sb, "...");
                }
                cbuf_append(&sb, "\n");
            }
        } else if (msgs[i].tool_calls && msgs[i].tool_call_count > 0) {
            cbuf_append(&sb, "- assistant tool_calls: ");
            for (size_t j = 0; j < msgs[i].tool_call_count && j < 6; j++) {
                if (j > 0) {
                    cbuf_append(&sb, ", ");
                }
                cbuf_append(&sb, msgs[i].tool_calls[j].name ? msgs[i].tool_calls[j].name : "tool");
            }
            cbuf_append(&sb, "\n");
        }
    }
    return sb.data;
}

static size_t
transcript_budget_bytes(const coding_compact_options_t* opts)
{
    int    ctx_win = coding_compact_resolve_context_window(opts ? opts->context_window : 0);
    size_t cap = (size_t)ctx_win * 2;
    if (cap < 12000) {
        cap = 12000;
    }
    if (cap > 120000) {
        cap = 120000;
    }
    return cap;
}

static char*
build_transcript_json(const csilk_json_t*             old,
                      size_t                          sys_end,
                      size_t                          summarize_end,
                      const coding_compact_options_t* opts,
                      const touched_files_t*          tf)
{
    const size_t max_bytes = transcript_budget_bytes(opts);
    const csilk_json_t* first = csilk_json_array_get(old, sys_end);
    bool has_prior = (first && (csilk_json_get_object(first, "pico_compact") != NULL ||
                                is_compact_summary_text(csilk_json_get_string(first, "content"))));

    cbuf_t tr = {0};
    cbuf_append(&tr, "Summarize the following software engineering conversation transcript.\n\n");
    append_prompt_context_blocks(&tr, opts, tf, has_prior);
    cbuf_append(&tr, "Transcript:\n");

    for (size_t i = sys_end; i < summarize_end && tr.len + 128 < max_bytes; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        if (!m) {
            continue;
        }
        const char* role = csilk_json_get_string(m, "role");
        const char* content = csilk_json_get_string(m, "content");
        const char* tcid = csilk_json_get_string(m, "tool_call_id");
        cbuf_append(&tr, "[");
        cbuf_append(&tr, role ? role : "msg");
        if (tcid && tcid[0]) {
            cbuf_append(&tr, " ");
            cbuf_append(&tr, tcid);
        }
        cbuf_append(&tr, "]: ");
        size_t rem = max_bytes > tr.len ? (max_bytes - tr.len) : 0;
        size_t per_msg = rem < 4000 ? rem : 4000;
        if (content && content[0] && per_msg > 32) {
            append_clamped_message_text(&tr, content, per_msg);
        }
        const csilk_json_t* tcs = csilk_json_get_array(m, "tool_calls");
        if (tcs && csilk_json_is_array(tcs) && csilk_json_array_size(tcs) > 0 && tr.len + 64 < max_bytes) {
            cbuf_append(&tr, " [tool_calls: ");
            size_t tn = csilk_json_array_size(tcs);
            for (size_t j = 0; j < tn && tr.len + 64 < max_bytes; j++) {
                const csilk_json_t* tc = csilk_json_array_get(tcs, j);
                const char*         nm = tc ? csilk_json_get_string(tc, "name") : NULL;
                const char*         args = tc ? csilk_json_get_string(tc, "arguments") : NULL;
                if (tc) {
                    const csilk_json_t* fn = csilk_json_get_object(tc, "function");
                    if (fn) {
                        if (!nm) {
                            nm = csilk_json_get_string(fn, "name");
                        }
                        if (!args) {
                            args = csilk_json_get_string(fn, "arguments");
                        }
                    }
                }
                if (j > 0) {
                    cbuf_append(&tr, "; ");
                }
                cbuf_append(&tr, nm ? nm : "tool");
                if (args && args[0]) {
                    char asnip[160];
                    sanitize_snippet(args, 140, asnip, sizeof(asnip));
                    cbuf_append(&tr, "(");
                    cbuf_append(&tr, asnip);
                    cbuf_append(&tr, ")");
                }
            }
            cbuf_append(&tr, "]");
        }
        cbuf_append(&tr, "\n");
    }
    return tr.data;
}

static char*
build_transcript_ai(const csilk_ai_message_t*       msgs,
                    size_t                          sys_end,
                    size_t                          summarize_end,
                    const coding_compact_options_t* opts,
                    const touched_files_t*          tf)
{
    const size_t max_bytes = transcript_budget_bytes(opts);
    bool         has_prior = is_compact_summary_text(msgs[sys_end].content);

    cbuf_t tr = {0};
    cbuf_append(&tr, "Summarize the following software engineering conversation transcript.\n\n");
    append_prompt_context_blocks(&tr, opts, tf, has_prior);
    cbuf_append(&tr, "Transcript:\n");

    for (size_t i = sys_end; i < summarize_end && tr.len + 128 < max_bytes; i++) {
        const char* role = msgs[i].role ? msgs[i].role : "msg";
        cbuf_append(&tr, "[");
        cbuf_append(&tr, role);
        if (msgs[i].tool_call_id && msgs[i].tool_call_id[0]) {
            cbuf_append(&tr, " ");
            cbuf_append(&tr, msgs[i].tool_call_id);
        }
        cbuf_append(&tr, "]: ");
        size_t rem = max_bytes > tr.len ? (max_bytes - tr.len) : 0;
        size_t per_msg = rem < 4000 ? rem : 4000;
        if (msgs[i].content && msgs[i].content[0] && per_msg > 32) {
            append_clamped_message_text(&tr, msgs[i].content, per_msg);
        }
        if (msgs[i].tool_calls && msgs[i].tool_call_count > 0 && tr.len + 64 < max_bytes) {
            cbuf_append(&tr, " [tool_calls: ");
            for (size_t j = 0; j < msgs[i].tool_call_count && tr.len + 64 < max_bytes; j++) {
                if (j > 0) {
                    cbuf_append(&tr, "; ");
                }
                cbuf_append(&tr, msgs[i].tool_calls[j].name ? msgs[i].tool_calls[j].name : "tool");
                if (msgs[i].tool_calls[j].arguments && msgs[i].tool_calls[j].arguments[0]) {
                    char asnip[160];
                    sanitize_snippet(msgs[i].tool_calls[j].arguments, 140, asnip, sizeof(asnip));
                    cbuf_append(&tr, "(");
                    cbuf_append(&tr, asnip);
                    cbuf_append(&tr, ")");
                }
            }
            cbuf_append(&tr, "]");
        }
        cbuf_append(&tr, "\n");
    }
    return tr.data;
}

/* -------------------------------------------------------------------------- */
/* Full compaction entrypoints                                                */
/* -------------------------------------------------------------------------- */

static void
init_result(coding_compact_result_t* out, coding_compact_trigger_t trigger, size_t n, size_t tok)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->strategy = CODING_COMPACT_STRATEGY_NONE;
    out->messages_before = n;
    out->messages_after = n;
    out->tokens_before = tok;
    out->tokens_after = tok;
    snprintf(out->trigger_name, sizeof(out->trigger_name), "%s", coding_compact_trigger_to_string(trigger));
    snprintf(out->strategy_name, sizeof(out->strategy_name), "none");
}

int
coding_compact_history(csilk_json_t**                  history_ptr,
                       const coding_compact_options_t* opts,
                       coding_compact_result_t*        out_res)
{
    coding_compact_options_t def_opts;
    if (!opts) {
        coding_compact_options_init(&def_opts);
        opts = &def_opts;
    }
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        if (out_res) {
            init_result(out_res, opts->trigger, 0, 0);
        }
        return -1;
    }

    csilk_json_t* old = *history_ptr;
    size_t        n = csilk_json_array_size(old);
    size_t        tok_before = coding_compact_estimate_history_tokens(old);
    coding_compact_result_t local_res;
    init_result(&local_res, opts->trigger, n, tok_before);

    size_t sys_end = 0;
    while (sys_end < n && json_msg_is_role(csilk_json_array_get(old, sys_end), "system")) {
        sys_end++;
    }

    size_t summarize_end = compute_split_end_generic(
        n, sys_end, tok_before, opts, json_is_tool_cb, json_has_tcs_cb, json_tok_cb, old);
    if (summarize_end <= sys_end) {
        if (out_res) {
            *out_res = local_res;
        }
        return 0;
    }

    if (opts->run_hooks && opts->workspace_root && opts->workspace_root[0]) {
        char reason[256] = {0};
        if (!coding_hooks_run_pre_compact(opts->workspace_root,
                                          opts->session_id,
                                          local_res.trigger_name,
                                          n,
                                          tok_before,
                                          opts->focus,
                                          reason,
                                          sizeof(reason))) {
            local_res.blocked_by_hook = true;
            snprintf(local_res.block_reason,
                     sizeof(local_res.block_reason),
                     "%s",
                     reason[0] ? reason : "Blocked by PreCompact hook (exit 2)");
            if (out_res) {
                *out_res = local_res;
            }
            return 0;
        }
    }

    touched_files_t tf;
    collect_touched_files_json(&tf, old, sys_end, summarize_end, opts->modified_files_summary);

    char*                     final_summary = NULL;
    coding_compact_strategy_t strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    if (opts->allow_llm) {
        char* transcript = build_transcript_json(old, sys_end, summarize_end, opts, &tf);
        if (transcript) {
            final_summary = run_llm_compaction_summary(transcript, opts);
            free(transcript);
            if (final_summary) {
                strategy = CODING_COMPACT_STRATEGY_LLM;
            }
        }
    }
    if (!final_summary) {
        final_summary = build_heuristic_summary_json(old, sys_end, summarize_end, opts, &tf);
        strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    }
    if (!final_summary) {
        if (out_res) {
            *out_res = local_res;
        }
        return -1;
    }

    csilk_json_t* next = csilk_json_array();
    for (size_t i = 0; i < sys_end; i++) {
        csilk_json_t* cp = csilk_json_copy(csilk_json_array_get(old, i));
        if (cp) {
            csilk_json_array_append(next, cp);
        }
    }

    size_t tok_after = coding_compact_estimate_text_tokens(final_summary) + 6;
    for (size_t i = 0; i < sys_end; i++) {
        tok_after += coding_compact_estimate_json_msg_tokens(csilk_json_array_get(old, i));
    }
    for (size_t i = summarize_end; i < n; i++) {
        tok_after += coding_compact_estimate_json_msg_tokens(csilk_json_array_get(old, i));
    }

    size_t        compacted_cnt = summarize_end - sys_end;
    csilk_json_t* sum_msg = csilk_json_object();
    csilk_json_add_string(sum_msg, "role", "user");
    csilk_json_add_string(sum_msg, "content", final_summary);
    csilk_json_t* meta = csilk_json_object();
    csilk_json_add_int(meta, "version", 1);
    csilk_json_add_string(meta, "trigger", local_res.trigger_name);
    csilk_json_add_string(meta, "strategy", coding_compact_strategy_to_string(strategy));
    csilk_json_add_number(meta, "compacted_messages", (double)compacted_cnt);
    csilk_json_add_number(meta, "tokens_before", (double)tok_before);
    csilk_json_add_number(meta, "tokens_after", (double)tok_after);
    csilk_json_add_number(meta, "timestamp", (double)time(NULL));
    if (opts->focus && opts->focus[0]) {
        csilk_json_add_string(meta, "focus", opts->focus);
    }
    csilk_json_add_object(sum_msg, "pico_compact", meta);
    csilk_json_array_append(next, sum_msg);

    if (summarize_end < n) {
        const csilk_json_t* first_tail = csilk_json_array_get(old, summarize_end);
        const char*         tail_role = first_tail ? csilk_json_get_string(first_tail, "role") : NULL;
        if (tail_role && strcmp(tail_role, "user") == 0) {
            csilk_json_t* bridge = csilk_json_object();
            csilk_json_add_string(bridge, "role", "assistant");
            csilk_json_add_string(
                bridge,
                "content",
                "Acknowledged. I have the compacted context and will continue from here.");
            csilk_json_array_append(next, bridge);
            tok_after += 16;
        }
    }

    for (size_t i = summarize_end; i < n; i++) {
        csilk_json_t* item = csilk_json_array_get(old, i);
        if (!item) {
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(item);
        if (!cp) {
            size_t sl = 0;
            char*  ss = csilk_json_serialize(item, &sl);
            if (ss) {
                cp = csilk_json_parse(ss);
                free(ss);
            }
        }
        if (cp) {
            csilk_json_array_append(next, cp);
        }
    }

    csilk_json_free(old);
    *history_ptr = next;

    local_res.strategy = strategy;
    snprintf(local_res.strategy_name,
             sizeof(local_res.strategy_name),
             "%s",
             coding_compact_strategy_to_string(strategy));
    local_res.compacted = true;
    local_res.messages_after = csilk_json_array_size(next);
    local_res.messages_compacted = compacted_cnt;
    local_res.tokens_after = tok_after;
    local_res.summary = final_summary;

    if (opts->run_hooks && opts->workspace_root && opts->workspace_root[0]) {
        coding_hooks_run_post_compact(opts->workspace_root,
                                      opts->session_id,
                                      local_res.trigger_name,
                                      local_res.strategy_name,
                                      local_res.messages_compacted,
                                      local_res.tokens_before,
                                      local_res.tokens_after,
                                      local_res.summary);
    }

    if (out_res) {
        *out_res = local_res;
    } else {
        coding_compact_result_free(&local_res);
    }
    return 0;
}

static void
free_ai_message_contents(csilk_ai_message_t* m)
{
    if (!m) {
        return;
    }
    free((void*)m->content);
    free((void*)m->tool_call_id);
    if (m->tool_calls) {
        for (size_t j = 0; j < m->tool_call_count; j++) {
            free(m->tool_calls[j].id);
            free(m->tool_calls[j].name);
            free(m->tool_calls[j].arguments);
        }
        free(m->tool_calls);
    }
    m->content = NULL;
    m->tool_call_id = NULL;
    m->tool_calls = NULL;
    m->tool_call_count = 0;
}

int
coding_compact_ai_messages(csilk_ai_message_t**            msgs_pptr,
                           size_t*                         mc_ptr,
                           const coding_compact_options_t* opts,
                           coding_compact_result_t*        out_res)
{
    coding_compact_options_t def_opts;
    if (!opts) {
        coding_compact_options_init(&def_opts);
        opts = &def_opts;
    }
    if (!msgs_pptr || !*msgs_pptr || !mc_ptr) {
        if (out_res) {
            init_result(out_res, opts->trigger, 0, 0);
        }
        return -1;
    }

    csilk_ai_message_t*     msgs = *msgs_pptr;
    size_t                  n = *mc_ptr;
    size_t                  tok_before = coding_compact_estimate_ai_messages_tokens(msgs, n);
    coding_compact_result_t local_res;
    init_result(&local_res, opts->trigger, n, tok_before);

    size_t sys_end = 0;
    while (sys_end < n && msgs[sys_end].role && strcmp(msgs[sys_end].role, "system") == 0) {
        sys_end++;
    }

    size_t summarize_end = compute_split_end_generic(
        n, sys_end, tok_before, opts, ai_is_tool_cb, ai_has_tcs_cb, ai_tok_cb, msgs);
    if (summarize_end <= sys_end) {
        if (out_res) {
            *out_res = local_res;
        }
        return 0;
    }

    if (opts->run_hooks && opts->workspace_root && opts->workspace_root[0]) {
        char reason[256] = {0};
        if (!coding_hooks_run_pre_compact(opts->workspace_root,
                                          opts->session_id,
                                          local_res.trigger_name,
                                          n,
                                          tok_before,
                                          opts->focus,
                                          reason,
                                          sizeof(reason))) {
            local_res.blocked_by_hook = true;
            snprintf(local_res.block_reason,
                     sizeof(local_res.block_reason),
                     "%s",
                     reason[0] ? reason : "Blocked by PreCompact hook (exit 2)");
            if (out_res) {
                *out_res = local_res;
            }
            return 0;
        }
    }

    touched_files_t tf;
    collect_touched_files_ai(&tf, msgs, sys_end, summarize_end, opts->modified_files_summary);

    char*                     final_summary = NULL;
    coding_compact_strategy_t strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    if (opts->allow_llm) {
        char* transcript = build_transcript_ai(msgs, sys_end, summarize_end, opts, &tf);
        if (transcript) {
            final_summary = run_llm_compaction_summary(transcript, opts);
            free(transcript);
            if (final_summary) {
                strategy = CODING_COMPACT_STRATEGY_LLM;
            }
        }
    }
    if (!final_summary) {
        final_summary = build_heuristic_summary_ai(msgs, sys_end, summarize_end, opts, &tf);
        strategy = CODING_COMPACT_STRATEGY_HEURISTIC;
    }
    if (!final_summary) {
        if (out_res) {
            *out_res = local_res;
        }
        return -1;
    }

    char* summary_for_msg = strdup(final_summary);
    if (!summary_for_msg) {
        free(final_summary);
        if (out_res) {
            *out_res = local_res;
        }
        return -1;
    }

    size_t tail_count = n - summarize_end;
    bool   need_bridge = false;
    if (tail_count > 0 && msgs[summarize_end].role &&
        strcmp(msgs[summarize_end].role, "user") == 0) {
        need_bridge = true;
    }
    size_t new_mc = sys_end + 1 + (need_bridge ? 1 : 0) + tail_count;
    char*  bridge_copy = NULL;
    if (need_bridge) {
        bridge_copy =
            strdup("Acknowledged. I have the compacted context and will continue from here.");
        if (!bridge_copy) {
            need_bridge = false;
            new_mc = sys_end + 1 + tail_count;
        }
    }
    if (need_bridge && new_mc > n) {
        csilk_ai_message_t* grown =
            (csilk_ai_message_t*)realloc(msgs, sizeof(csilk_ai_message_t) * new_mc);
        if (!grown) {
            free(bridge_copy);
            bridge_copy = NULL;
            need_bridge = false;
            new_mc = sys_end + 1 + tail_count;
        } else {
            msgs = grown;
            *msgs_pptr = grown;
        }
    }

    size_t compacted_cnt = summarize_end - sys_end;
    for (size_t i = sys_end; i < summarize_end; i++) {
        free_ai_message_contents(&msgs[i]);
    }
    size_t dst_tail = sys_end + 1 + (need_bridge ? 1 : 0);
    if (tail_count > 0 && dst_tail != summarize_end) {
        memmove(&msgs[dst_tail],
                &msgs[summarize_end],
                tail_count * sizeof(csilk_ai_message_t));
    }
    msgs[sys_end] = (csilk_ai_message_t){
        .role = compact_role_literal("user"),
        .content = summary_for_msg,
        .tool_call_id = NULL,
        .tool_calls = NULL,
        .tool_call_count = 0,
    };
    if (need_bridge) {
        msgs[sys_end + 1] = (csilk_ai_message_t){
            .role = compact_role_literal("assistant"),
            .content = bridge_copy,
            .tool_call_id = NULL,
            .tool_calls = NULL,
            .tool_call_count = 0,
        };
    }
    *mc_ptr = new_mc;

    size_t tok_after = coding_compact_estimate_ai_messages_tokens(msgs, new_mc);
    local_res.strategy = strategy;
    snprintf(local_res.strategy_name,
             sizeof(local_res.strategy_name),
             "%s",
             coding_compact_strategy_to_string(strategy));
    local_res.compacted = true;
    local_res.messages_after = new_mc;
    local_res.messages_compacted = compacted_cnt;
    local_res.tokens_after = tok_after;
    local_res.summary = final_summary;

    if (opts->run_hooks && opts->workspace_root && opts->workspace_root[0]) {
        coding_hooks_run_post_compact(opts->workspace_root,
                                      opts->session_id,
                                      local_res.trigger_name,
                                      local_res.strategy_name,
                                      local_res.messages_compacted,
                                      local_res.tokens_before,
                                      local_res.tokens_after,
                                      local_res.summary);
    }

    if (out_res) {
        *out_res = local_res;
    } else {
        coding_compact_result_free(&local_res);
    }
    return 0;
}
