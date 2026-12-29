#include "services/ai/coding/context/coding_execution_policy_internal.h"
#include "services/ai/coding/context/coding_execution_policy.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} strbuf_t;

static void
strbuf_free(strbuf_t* b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static bool
strbuf_push(strbuf_t* b, char c)
{
    if (b->len + 2 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 32;
        char*  nd = (char*)realloc(b->data, ncap);
        if (!nd) {
            return false;
        }
        b->data = nd;
        b->cap = ncap;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
    return true;
}

static void
words_free(coding_exec_words_t* w)
{
    if (!w) {
        return;
    }
    for (int i = 0; i < w->len; i++) {
        free(w->items[i]);
    }
    free(w->items);
    w->items = NULL;
    w->len = 0;
    w->cap = 0;
}

static bool
words_push(coding_exec_words_t* w, const char* s)
{
    if (w->len >= w->cap) {
        int    ncap = w->cap ? w->cap * 2 : 8;
        char** ni = (char**)realloc(w->items, (size_t)ncap * sizeof(char*));
        if (!ni) {
            return false;
        }
        w->items = ni;
        w->cap = ncap;
    }
    char* dup = strdup(s ? s : "");
    if (!dup) {
        return false;
    }
    w->items[w->len++] = dup;
    return true;
}

void
coding_exec_policy_segments_free(coding_exec_segments_t* s)
{
    if (!s) {
        return;
    }
    for (int i = 0; i < s->len; i++) {
        words_free(s->items[i]);
        free(s->items[i]);
    }
    free(s->items);
    s->items = NULL;
    s->len = 0;
    s->cap = 0;
}

static coding_exec_words_t*
segments_new_segment(coding_exec_segments_t* segs)
{
    if (segs->len >= segs->cap) {
        int       ncap = segs->cap ? segs->cap * 2 : 4;
        coding_exec_words_t** ni = (coding_exec_words_t**)realloc(segs->items, (size_t)ncap * sizeof(coding_exec_words_t*));
        if (!ni) {
            return NULL;
        }
        segs->items = ni;
        segs->cap = ncap;
    }
    coding_exec_words_t* w = (coding_exec_words_t*)calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    segs->items[segs->len++] = w;
    return w;
}

static bool
is_separator(char c)
{
    return c == ';' || c == '\n' || c == '&' || c == '|' || c == '(' || c == ')';
}

bool
coding_exec_policy_lex_segments(const char* cmd, coding_exec_segments_t* segs)
{
    strbuf_t word = {0};
    coding_exec_words_t* cur_seg = NULL;
    bool     has_word = false;
    int      quote = 0; /* 0 none, 1 single, 2 double */

    for (size_t i = 0; cmd[i]; i++) {
        char c = cmd[i];
        if (quote == 1) {
            if (c == '\'') {
                quote = 0;
            } else if (!strbuf_push(&word, c)) {
                goto fail;
            }
            continue;
        }
        if (quote != 1) {
            if (c == '`' || (c == '$' && cmd[i + 1] == '(')) {
                goto fail;
            }
        }
        if (c == '\\' && quote != 1) {
            if (!cmd[i + 1]) {
                goto fail;
            }
            if (!strbuf_push(&word, cmd[++i])) {
                goto fail;
            }
            has_word = true;
            continue;
        }
        if (c == '\'' && quote == 0) {
            quote = 1;
            has_word = true;
            continue;
        }
        if (c == '"' && quote == 0) {
            quote = 2;
            has_word = true;
            continue;
        }
        if (c == '"' && quote == 2) {
            quote = 0;
            continue;
        }
        if (quote == 2) {
            if (!strbuf_push(&word, c)) {
                goto fail;
            }
            has_word = true;
            continue;
        }
        if (is_separator(c) || isspace((unsigned char)c) || c == '<' || c == '>') {
            if (has_word) {
                if (!cur_seg) {
                    cur_seg = segments_new_segment(segs);
                    if (!cur_seg) {
                        goto fail;
                    }
                }
                if (!words_push(cur_seg, word.data ? word.data : "")) {
                    goto fail;
                }
                word.len = 0;
                if (word.data) {
                    word.data[0] = '\0';
                }
                has_word = false;
            }
            if (is_separator(c)) {
                cur_seg = NULL;
            }
            continue;
        }
        if (!strbuf_push(&word, c)) {
            goto fail;
        }
        has_word = true;
    }
    if (quote != 0) {
        goto fail;
    }
    if (has_word) {
        if (!cur_seg) {
            cur_seg = segments_new_segment(segs);
            if (!cur_seg) {
                goto fail;
            }
        }
        if (!words_push(cur_seg, word.data ? word.data : "")) {
            goto fail;
        }
    }
    strbuf_free(&word);
    return true;

fail:
    strbuf_free(&word);
    return false;
}
