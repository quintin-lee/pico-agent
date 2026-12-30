#include "services/ai/coding/review/coding_review_findings.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    coding_review_finding_t* items;
    size_t                   count;
    size_t                   cap;
} findings_store_t;

static pthread_mutex_t  s_findings_lock = PTHREAD_MUTEX_INITIALIZER;
static findings_store_t s_store;

static void
set_err(char* buf, size_t cap, const char* fmt, ...)
{
    if (!buf || cap == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
}

void
coding_review_finding_free(coding_review_finding_t* f)
{
    if (!f) {
        return;
    }
    free(f->title);
    free(f->body);
    free(f->file_path);
    free(f->suggestion);
    free(f->suggested_code);
    memset(f, 0, sizeof(*f));
}

static void
free_item_fields(coding_review_finding_t* f)
{
    coding_review_finding_free(f);
}

static bool
nonempty_trimmed(const char* s)
{
    if (!s) {
        return false;
    }
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    return *s != '\0';
}

static int
parse_priority(const char* raw, char out[4])
{
    if (!raw) {
        return -1;
    }
    while (*raw && isspace((unsigned char)*raw)) {
        raw++;
    }
    char up[8];
    size_t n = 0;
    while (raw[n] && !isspace((unsigned char)raw[n]) && n + 1 < sizeof(up)) {
        up[n] = (char)toupper((unsigned char)raw[n]);
        n++;
    }
    up[n] = '\0';
    if (n != 2 || up[0] != 'P' || up[1] < '0' || up[1] > '3') {
        return -1;
    }
    out[0] = up[0];
    out[1] = up[1];
    out[2] = '\0';
    return 0;
}

static bool
parse_positive_int(const csilk_json_t* args, const char* key, int* out)
{
    const csilk_json_t* node = csilk_json_get(args, key);
    if (!node || !csilk_json_is_number(node)) {
        return false;
    }
    double dv = csilk_json_number_value(node);
    if (!isfinite(dv) || dv < 1 || dv > 100000000.0 || dv != floor(dv)) {
        return false;
    }
    *out = (int)dv;
    return true;
}

int
coding_review_findings_add_json(const csilk_json_t*      args,
                                coding_review_finding_t* out,
                                char*                    err_buf,
                                size_t                   err_cap)
{
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!args || !csilk_json_is_object(args)) {
        set_err(err_buf, err_cap, "report_finding: invalid arguments: expected JSON object");
        return -1;
    }
    const char* title = csilk_json_get_string(args, "title");
    const char* body = csilk_json_get_string(args, "body");
    const char* file_path = csilk_json_get_string(args, "file_path");
    const char* suggestion = csilk_json_get_string(args, "suggestion");
    const char* suggested_code = csilk_json_get_string(args, "suggested_code");
    const char* priority_raw = csilk_json_get_string(args, "priority");

    if (!nonempty_trimmed(title) || !nonempty_trimmed(body)) {
        set_err(err_buf, err_cap, "report_finding: `title` and `body` must be non-empty.");
        return -1;
    }
    if (!nonempty_trimmed(file_path)) {
        set_err(err_buf, err_cap, "report_finding: `file_path` must be non-empty.");
        return -1;
    }
    char priority[4];
    if (parse_priority(priority_raw, priority) != 0) {
        set_err(err_buf,
                err_cap,
                "report_finding: `priority` must be one of P0|P1|P2|P3 (got \"%s\").",
                priority_raw ? priority_raw : "");
        return -1;
    }
    const csilk_json_t* conf_node = csilk_json_get(args, "confidence");
    if (!conf_node || !csilk_json_is_number(conf_node)) {
        set_err(err_buf, err_cap, "report_finding: `confidence` must be in 0.0..=1.0.");
        return -1;
    }
    double confidence = csilk_json_number_value(conf_node);
    if (!isfinite(confidence) || confidence < 0.0 || confidence > 1.0) {
        set_err(err_buf,
                err_cap,
                "report_finding: `confidence` must be in 0.0..=1.0 (got %g).",
                confidence);
        return -1;
    }
    int line_start = 0;
    if (!parse_positive_int(args, "line_start", &line_start)) {
        set_err(err_buf, err_cap, "report_finding: `line_start` must be a positive integer.");
        return -1;
    }
    int line_end = line_start;
    const csilk_json_t* end_node = csilk_json_get(args, "line_end");
    if (end_node && !csilk_json_is_null(end_node)) {
        int parsed_end = 0;
        if (!parse_positive_int(args, "line_end", &parsed_end)) {
            set_err(err_buf, err_cap, "report_finding: `line_end` must be a positive integer.");
            return -1;
        }
        if (parsed_end > line_end) {
            line_end = parsed_end;
        }
    }
    const csilk_json_t* sug_node = csilk_json_get(args, "suggestion");
    if (!sug_node || !csilk_json_is_string(sug_node) || !suggestion) {
        set_err(err_buf, err_cap, "report_finding: `suggestion` must be a string.");
        return -1;
    }
    if (suggested_code && !csilk_json_is_string(csilk_json_get(args, "suggested_code"))) {
        set_err(err_buf, err_cap, "report_finding: `suggested_code` must be a string.");
        return -1;
    }

    coding_review_finding_t f;
    memset(&f, 0, sizeof(f));
    f.title = strdup(title);
    f.body = strdup(body);
    snprintf(f.priority, sizeof(f.priority), "%s", priority);
    f.confidence = confidence;
    f.file_path = strdup(file_path);
    f.line_start = line_start;
    f.line_end = line_end;
    f.suggestion = strdup(suggestion);
    f.suggested_code = strdup(suggested_code ? suggested_code : "");
    if (!f.title || !f.body || !f.file_path || !f.suggestion || !f.suggested_code) {
        coding_review_finding_free(&f);
        set_err(err_buf, err_cap, "report_finding: out of memory");
        return -1;
    }

    pthread_mutex_lock(&s_findings_lock);
    if (s_store.count == s_store.cap) {
        size_t ncap = s_store.cap ? s_store.cap * 2 : 8;
        coding_review_finding_t* n =
            (coding_review_finding_t*)realloc(s_store.items, ncap * sizeof(*n));
        if (!n) {
            pthread_mutex_unlock(&s_findings_lock);
            coding_review_finding_free(&f);
            set_err(err_buf, err_cap, "report_finding: out of memory");
            return -1;
        }
        s_store.items = n;
        s_store.cap = ncap;
    }
    s_store.items[s_store.count++] = f;
    pthread_mutex_unlock(&s_findings_lock);

    if (out) {
        coding_review_finding_t copy = {0};
        copy.title = strdup(f.title);
        copy.body = strdup(f.body);
        snprintf(copy.priority, sizeof(copy.priority), "%s", f.priority);
        copy.confidence = f.confidence;
        copy.file_path = strdup(f.file_path);
        copy.line_start = f.line_start;
        copy.line_end = f.line_end;
        copy.suggestion = strdup(f.suggestion);
        copy.suggested_code = strdup(f.suggested_code);
        if (!copy.title || !copy.body || !copy.file_path || !copy.suggestion ||
            !copy.suggested_code) {
            coding_review_finding_free(&copy);
        } else {
            *out = copy;
        }
    }
    return 0;
}

int
coding_review_findings_count(void)
{
    pthread_mutex_lock(&s_findings_lock);
    int n = (int)s_store.count;
    pthread_mutex_unlock(&s_findings_lock);
    return n;
}

void
coding_review_findings_clear(void)
{
    pthread_mutex_lock(&s_findings_lock);
    for (size_t i = 0; i < s_store.count; i++) {
        free_item_fields(&s_store.items[i]);
    }
    free(s_store.items);
    s_store.items = NULL;
    s_store.count = 0;
    s_store.cap = 0;
    pthread_mutex_unlock(&s_findings_lock);
}

static csilk_json_t*
finding_to_json(const coding_review_finding_t* f)
{
    csilk_json_t* o = csilk_json_object();
    if (!o) {
        return NULL;
    }
    csilk_json_add_string(o, "title", f->title ? f->title : "");
    csilk_json_add_string(o, "body", f->body ? f->body : "");
    csilk_json_add_string(o, "priority", f->priority);
    csilk_json_add_number(o, "confidence", f->confidence);
    csilk_json_add_string(o, "file_path", f->file_path ? f->file_path : "");
    csilk_json_add_int(o, "line_start", f->line_start);
    csilk_json_add_int(o, "line_end", f->line_end);
    csilk_json_add_string(o, "suggestion", f->suggestion ? f->suggestion : "");
    csilk_json_add_string(o, "suggested_code", f->suggested_code ? f->suggested_code : "");
    return o;
}

char*
coding_review_findings_snapshot_json(void)
{
    pthread_mutex_lock(&s_findings_lock);
    csilk_json_t* arr = csilk_json_array();
    if (arr) {
        for (size_t i = 0; i < s_store.count; i++) {
            csilk_json_t* o = finding_to_json(&s_store.items[i]);
            if (o) {
                csilk_json_array_append(arr, o);
            }
        }
    }
    pthread_mutex_unlock(&s_findings_lock);
    if (!arr) {
        return NULL;
    }
    size_t len = 0;
    char*  out = csilk_json_serialize(arr, &len);
    csilk_json_free(arr);
    return out;
}

char*
coding_review_findings_format_markdown(void)
{
    pthread_mutex_lock(&s_findings_lock);
    if (s_store.count == 0) {
        pthread_mutex_unlock(&s_findings_lock);
        return strdup("");
    }
    size_t cap = 256;
    for (size_t i = 0; i < s_store.count; i++) {
        size_t add = 256 + (s_store.items[i].body ? strlen(s_store.items[i].body) : 0) +
                     (s_store.items[i].suggestion ? strlen(s_store.items[i].suggestion) : 0) +
                     (s_store.items[i].suggested_code ? strlen(s_store.items[i].suggested_code) : 0);
        cap += add;
    }
    char*  out = (char*)malloc(cap);
    if (!out) {
        pthread_mutex_unlock(&s_findings_lock);
        return NULL;
    }
    size_t pos = (size_t)snprintf(out, cap, "## Review findings\n");
    for (size_t i = 0; i < s_store.count; i++) {
        const coding_review_finding_t* f = &s_store.items[i];
        pos += (size_t)snprintf(out + pos,
                                cap - pos,
                                "\n### [%s] %s\n- Location: `%s:%d`\n- Confidence: %.2f\n\n%s\n\n- Suggestion: %s\n",
                                f->priority,
                                f->title ? f->title : "",
                                f->file_path ? f->file_path : "",
                                f->line_start,
                                f->confidence,
                                f->body ? f->body : "",
                                f->suggestion ? f->suggestion : "");
        if (f->suggested_code && f->suggested_code[0]) {
            pos += (size_t)snprintf(out + pos,
                                    cap - pos,
                                    "\nSuggested code:\n```\n%s\n```\n",
                                    f->suggested_code);
        }
    }
    pthread_mutex_unlock(&s_findings_lock);
    if (pos >= cap) {
        pos = cap - 1;
    }
    out[pos] = '\0';
    return out;
}
