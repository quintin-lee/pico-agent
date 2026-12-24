#ifndef PICO_AGENT_CODING_COMPACT_PRIV_H
#define PICO_AGENT_CODING_COMPACT_PRIV_H

#include "services/ai/coding/compact/coding_compact.h"

#include <stdbool.h>
#include <stddef.h>

#define CODING_COMPACT_MAX_TOUCHED_FILES 24

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} coding_compact_buf_t;

typedef struct {
    char   paths[CODING_COMPACT_MAX_TOUCHED_FILES][256];
    size_t count;
} coding_compact_touched_files_t;

/* Exported by coding_compact_tokens.c */
void   coding_compact_buf_append_n(coding_compact_buf_t* b, const char* s, size_t n);
void   coding_compact_buf_append(coding_compact_buf_t* b, const char* s);
size_t coding_compact_utf8_safe_prefix_len(const char* s, size_t max_len);
size_t coding_compact_utf8_safe_suffix_offset(const char* s, size_t slen, size_t tail_bytes);
bool   coding_compact_is_summary_text(const char* s);
void   coding_compact_sanitize_snippet(const char* src, size_t max_bytes, char* out, size_t cap);

/* Exported by coding_compact_summary.c */
void  coding_compact_collect_touched_files_json(coding_compact_touched_files_t* tf,
                                                const csilk_json_t*             old,
                                                size_t                          start,
                                                size_t                          end,
                                                const char*                     extra_summary);
void  coding_compact_collect_touched_files_ai(coding_compact_touched_files_t* tf,
                                              const csilk_ai_message_t*       msgs,
                                              size_t                          start,
                                              size_t                          end,
                                              const char*                     extra_summary);
char* coding_compact_run_llm_summary(const char*                     transcript,
                                     const coding_compact_options_t* opts);
char* coding_compact_build_heuristic_summary_json(const csilk_json_t*                   old,
                                                  size_t                                sys_end,
                                                  size_t                                summarize_end,
                                                  const coding_compact_options_t*       opts,
                                                  const coding_compact_touched_files_t* tf);
char* coding_compact_build_heuristic_summary_ai(const csilk_ai_message_t*             msgs,
                                                size_t                                sys_end,
                                                size_t                                summarize_end,
                                                const coding_compact_options_t*       opts,
                                                const coding_compact_touched_files_t* tf);
char* coding_compact_build_transcript_json(const csilk_json_t*                   old,
                                           size_t                                sys_end,
                                           size_t                                summarize_end,
                                           const coding_compact_options_t*       opts,
                                           const coding_compact_touched_files_t* tf);
char* coding_compact_build_transcript_ai(const csilk_ai_message_t*             msgs,
                                         size_t                                sys_end,
                                         size_t                                summarize_end,
                                         const coding_compact_options_t*       opts,
                                         const coding_compact_touched_files_t* tf);

#endif /* PICO_AGENT_CODING_COMPACT_PRIV_H */
