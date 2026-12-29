#ifndef PICO_AGENT_CODING_COMPACT_PRIV_H
#define PICO_AGENT_CODING_COMPACT_PRIV_H

#include "services/ai/coding/compact/coding_compact.h"

#include <stdbool.h>
#include <stddef.h>

#define CODING_COMPACT_MAX_TOUCHED_FILES 32

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
} coding_compact_buf_t;

typedef struct {
    char   paths[CODING_COMPACT_MAX_TOUCHED_FILES][256];
    bool   modified[CODING_COMPACT_MAX_TOUCHED_FILES];
    size_t count;
} coding_compact_touched_files_t;

/* Exported by coding_compact_tokens.c */
void   coding_compact_buf_append_n(coding_compact_buf_t* b, const char* s, size_t n);
void   coding_compact_buf_append(coding_compact_buf_t* b, const char* s);
size_t coding_compact_utf8_safe_prefix_len(const char* s, size_t max_len);
size_t coding_compact_utf8_safe_suffix_offset(const char* s, size_t slen, size_t tail_bytes);
bool   coding_compact_is_summary_text(const char* s);
bool   coding_compact_is_bridge_text(const char* s);
void   coding_compact_sanitize_snippet(const char* src, size_t max_bytes, char* out, size_t cap);

/* Exported by coding_compact_split.c */
bool   coding_compact_json_msg_is_role(const csilk_json_t* m, const char* role);
size_t coding_compact_compute_split_json(const csilk_json_t*             old,
                                         size_t                          n,
                                         size_t                          sys_end,
                                         size_t                          tokens_before,
                                         const coding_compact_options_t* opts);
size_t coding_compact_compute_split_ai(const csilk_ai_message_t*       msgs,
                                       size_t                          n,
                                       size_t                          sys_end,
                                       size_t                          tokens_before,
                                       const coding_compact_options_t* opts);
void   coding_compact_free_ai_message_contents(csilk_ai_message_t* m);

/* Exported by coding_compact_files.c */
csilk_json_t* coding_compact_build_meta_json(const char* trigger_name,
                                             const char* strategy_name,
                                             size_t      compacted_cnt,
                                             size_t      tok_before,
                                             size_t      tok_after,
                                             const char* focus);
void          coding_compact_collect_touched_files_json(coding_compact_touched_files_t* tf,
                                                        const csilk_json_t*             old,
                                                        size_t                          start,
                                                        size_t                          end,
                                                        const char*                     extra_summary);
void          coding_compact_collect_touched_files_ai(coding_compact_touched_files_t* tf,
                                                      const csilk_ai_message_t*       msgs,
                                                      size_t                          start,
                                                      size_t                          end,
                                                      const char*                     extra_summary);

/* Exported by coding_compact_transcript.c */
void  coding_compact_append_plan_digest(coding_compact_buf_t* sb, const char* active_plan_json);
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

/* Exported by coding_compact_summary_llm.c */
char* coding_compact_run_llm_summary(const char*                     transcript,
                                     const coding_compact_options_t* opts);

/* Exported by coding_compact_precompute.c (internal apply seam used by the
 * runtime mid-turn compaction path). */
bool coding_compact_precompute_has_ready(void);
void coding_compact_precompute_clear_ready(void);
void coding_compact_precompute_cancel_session(const char* session_key);

/* Exported by coding_compact_sidecar.c / coding_compact_lifecycle.c */
char* coding_compact_precompute_sidecar_dir(void);
bool* coding_compact_active_read_exempt_ai(const csilk_ai_message_t* msgs,
                                           size_t                    mc,
                                           size_t                    hot_start);
bool* coding_compact_active_read_exempt_json(const csilk_json_t* old,
                                             size_t              n,
                                             size_t              hot_start);

/* Exported by coding_compact_summary_quality.c */
bool  coding_compact_summary_is_degenerate(const char* body);
bool  coding_compact_summary_passes_quality_check(const char* body);

/* Exported by coding_compact_summary.c */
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

#endif /* PICO_AGENT_CODING_COMPACT_PRIV_H */
