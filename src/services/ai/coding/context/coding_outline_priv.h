#ifndef PICO_AGENT_CODING_OUTLINE_PRIV_H
#define PICO_AGENT_CODING_OUTLINE_PRIV_H

#include "services/ai/coding/context/coding_outline.h"

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    char kind[24];
    char name[128];
    int  start_line;
    int  end_line;
    int  level; /* heading level for MD, indent for PY, start depth for braces */
} coding_outline_sym_t;

typedef struct {
    coding_outline_sym_t* items;
    size_t                count;
    size_t                cap;
    int                   max_symbols;
    bool                  truncated;
} coding_outline_vec_t;

typedef struct {
    char** lines;
    size_t count;
    size_t cap;
} coding_outline_lines_t;

typedef struct {
    bool in_block_comment;
    char quote; /* 0, '"', ''' */
} coding_outline_lex_t;

static inline bool
coding_outline_is_ident_char(unsigned char c)
{
    return isalnum(c) || c == '_' || c == '$';
}

static inline const char*
coding_outline_skip_ws(const char* p)
{
    while (p && (*p == ' ' || *p == '	')) {
        p++;
    }
    return p;
}

static inline void
coding_outline_read_ident(const char* p, char* out, size_t cap)
{
    size_t n = 0;
    while (*p && coding_outline_is_ident_char((unsigned char)*p) && n + 1 < cap) {
        out[n++] = *p++;
    }
    out[n] = '\0';
}

static inline bool
coding_outline_word_match(const char* p, const char* word)
{
    size_t wl = strlen(word);
    return strncmp(p, word, wl) == 0 && !coding_outline_is_ident_char((unsigned char)p[wl]);
}

/* Exported by coding_outline.c */
int  coding_outline_vec_push(coding_outline_vec_t* v,
                             const char*           kind,
                             const char*           name,
                             int                   start_line,
                             int                   end_line,
                             int                   level);
void coding_outline_update_brace_delta(const char*           line,
                                       coding_outline_lex_t* st,
                                       int*                  out_delta,
                                       bool*                 out_saw_open,
                                       bool*                 out_saw_close,
                                       bool                  c_style_comments);

/* Exported by coding_outline_langs.c */
bool coding_outline_scan_non_c_ext(const char*                   ext,
                                   const coding_outline_lines_t* fl,
                                   coding_outline_vec_t*         out);

#endif /* PICO_AGENT_CODING_OUTLINE_PRIV_H */
