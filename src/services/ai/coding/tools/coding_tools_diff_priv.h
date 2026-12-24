#ifndef PICO_AGENT_CODING_TOOLS_DIFF_PRIV_H
#define PICO_AGENT_CODING_TOOLS_DIFF_PRIV_H

#include "services/ai/coding/tools/coding_tools_diff.h"

#include <stdbool.h>
#include <stddef.h>

#define CODING_DIFF_PREVIEW_MAX_BYTES 12288

typedef struct {
    char** lines;
    size_t count;
} coding_diff_line_vec_t;

/* Exported by coding_tools_diff.c */
void                   coding_diff_lv_free(coding_diff_line_vec_t* lv);
bool                   coding_diff_lv_push(coding_diff_line_vec_t* lv,
                                           const char*             s,
                                           size_t                  len);
coding_diff_line_vec_t coding_diff_split_lines(const char* text, bool* had_trailing_nl);
char*                  coding_diff_join_lines(const coding_diff_line_vec_t* lv,
                                              bool                          trailing_nl,
                                              size_t*                       out_len);

#endif /* PICO_AGENT_CODING_TOOLS_DIFF_PRIV_H */
