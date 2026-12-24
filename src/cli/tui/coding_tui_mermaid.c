#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

uint64_t
tm_hash64(const void* data, size_t len)
{
    const unsigned char* p = (const unsigned char*)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int64_t
tm_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

typedef enum {
    TM_TYPE_NONE = 0,
    TM_TYPE_FLOW,
    TM_TYPE_SEQUENCE,
    TM_TYPE_CLASS,
    TM_TYPE_ER,
    TM_TYPE_STATE,
    TM_TYPE_PIE,
    TM_TYPE_GANTT,
    TM_TYPE_JOURNEY,
    TM_TYPE_TIMELINE,
    TM_TYPE_MINDMAP,
    TM_TYPE_GITGRAPH,
    TM_TYPE_QUADRANT
} tm_type_t;

static tm_type_t
tm_detect_type(const char* src, size_t len, const char** out_name)
{
    *out_name = NULL;
    size_t pos = 0;
    bool   front = false;
    bool   first = true;
    while (pos < len) {
        size_t end = pos;
        while (end < len && src[end] != '\n') {
            end++;
        }
        size_t s = pos;
        size_t e = end;
        while (s < e && (src[s] == ' ' || src[s] == '\t' || src[s] == '\r')) {
            s++;
        }
        while (e > s && (src[e - 1] == ' ' || src[e - 1] == '\t' || src[e - 1] == '\r')) {
            e--;
        }
        if (e - s >= 3 && memcmp(src + s, "---", 3) == 0 && (e - s == 3)) {
            front = !front;
            first = false;
            pos = end < len ? end + 1 : len;
            continue;
        }
        if (front || e == s || (e - s >= 2 && src[s] == '%' && src[s + 1] == '%')) {
            first = false;
            pos = end < len ? end + 1 : len;
            continue;
        }
        if (!first) {
            /* Only directives before the first header line can preceed it;
             * any blank/comment was skipped above. */
        }
        size_t k = s;
        while (k < e && (isalnum((unsigned char)src[k]) || src[k] == '-')) {
            k++;
        }
        size_t kl = k - s;
        if (kl == 0) {
            pos = end < len ? end + 1 : len;
            continue;
        }
#define TM_KW(lit) (kl == sizeof(lit) - 1 && memcmp(src + s, lit, sizeof(lit) - 1) == 0)
        if (TM_KW("flowchart") || (TM_KW("graph"))) {
            *out_name = TM_KW("flowchart") ? "flowchart" : "graph";
            return TM_TYPE_FLOW;
        }
        if (TM_KW("sequenceDiagram")) {
            *out_name = "sequence";
            return TM_TYPE_SEQUENCE;
        }
        if (TM_KW("classDiagram")) {
            *out_name = "class";
            return TM_TYPE_CLASS;
        }
        if (TM_KW("erDiagram")) {
            *out_name = "er";
            return TM_TYPE_ER;
        }
        if (TM_KW("stateDiagram-v2") || TM_KW("stateDiagram")) {
            *out_name = "state";
            return TM_TYPE_STATE;
        }
        if (TM_KW("pie")) {
            *out_name = "pie";
            return TM_TYPE_PIE;
        }
        if (TM_KW("gantt")) {
            *out_name = "gantt";
            return TM_TYPE_GANTT;
        }
        if (TM_KW("journey")) {
            *out_name = "journey";
            return TM_TYPE_JOURNEY;
        }
        if (TM_KW("timeline")) {
            *out_name = "timeline";
            return TM_TYPE_TIMELINE;
        }
        if (TM_KW("mindmap")) {
            *out_name = "mindmap";
            return TM_TYPE_MINDMAP;
        }
        if (TM_KW("gitGraph")) {
            *out_name = "gitGraph";
            return TM_TYPE_GITGRAPH;
        }
        if (TM_KW("quadrantChart")) {
            *out_name = "quadrant";
            return TM_TYPE_QUADRANT;
        }
#undef TM_KW
        (void)first;
        return TM_TYPE_NONE;
    }
    return TM_TYPE_NONE;
}

static uint64_t
theme_hash(const tui_theme_t* th)
{
    const char* name = th->name ? th->name : "";
    uint64_t    h = tm_hash64(name, strlen(name));
    uint64_t    flags = (uint64_t)(th->is_light ? 1 : 0) | (uint64_t)(th->is_mono ? 2 : 0);
    h ^= flags * 1099511628211ULL;
    return h;
}

static bool
dispatch_render(tm_type_t type, const char* src, size_t len, int max_cols,
                const tui_theme_t* th, tui_mermaid_result_t* out)
{
    switch (type) {
    case TM_TYPE_FLOW: return tm_render_flow(src, len, max_cols, th, out);
    case TM_TYPE_SEQUENCE: return tm_render_sequence(src, len, max_cols, th, out);
    case TM_TYPE_CLASS: return tm_render_class(src, len, max_cols, th, out);
    case TM_TYPE_ER: return tm_render_er(src, len, max_cols, th, out);
    case TM_TYPE_STATE: return tm_render_state(src, len, max_cols, th, out);
    case TM_TYPE_PIE: return tm_render_pie(src, len, max_cols, th, out);
    case TM_TYPE_GANTT: return tm_render_gantt(src, len, max_cols, th, out);
    case TM_TYPE_JOURNEY: return tm_render_journey(src, len, max_cols, th, out);
    case TM_TYPE_TIMELINE: return tm_render_timeline(src, len, max_cols, th, out);
    case TM_TYPE_MINDMAP: return tm_render_mindmap(src, len, max_cols, th, out);
    case TM_TYPE_GITGRAPH: return tm_render_gitgraph(src, len, max_cols, th, out);
    case TM_TYPE_QUADRANT: return tm_render_quadrant(src, len, max_cols, th, out);
    default: return false;
    }
}

bool
tui_mermaid_render(const char* src, size_t len, int max_cols, const tui_theme_t* th,
                   bool complete, tui_mermaid_result_t* out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (!src || len == 0 || len > TM_MAX_SRC_BYTES) {
        return false;
    }
    if (max_cols < 16) {
        max_cols = 16;
    }
    if (!th) {
        th = tui_theme_get(NULL);
    }
    const char* type_name = NULL;
    tm_type_t   type = tm_detect_type(src, len, &type_name);
    if (type == TM_TYPE_NONE || !type_name) {
        return false;
    }

    tm_cache_key_t key = {
        .src_hash = tm_hash64(src, len),
        .src_len = len,
        .cols = (uint64_t)max_cols,
        .theme_hash = theme_hash(th),
        .version = TM_PARSER_VERSION,
    };
    if (tm_cache_lookup(&key, out)) {
        return true;
    }

    static bool    s_attempted;
    static int64_t s_last_attempt;
    int64_t now = tm_now_ms();
    if (!complete && s_attempted && now - s_last_attempt >= 0 &&
        now - s_last_attempt < TM_STREAM_THROTTLE_MS) {
        return false;
    }
    s_attempted = true;
    s_last_attempt = now;

    char* buf = (char*)malloc(len + 1);
    if (!buf) {
        return false;
    }
    memcpy(buf, src, len);
    buf[len] = '\0';
    snprintf(out->type, sizeof(out->type), "%s", type_name);
    bool ok = dispatch_render(type, buf, len, max_cols, th, out);
    free(buf);
    if (!ok || out->count == 0) {
        tui_mermaid_result_free(out);
        return false;
    }
    tm_cache_store(&key, out);
    return true;
}
