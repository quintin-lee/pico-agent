#ifndef PICO_AGENT_CODING_COMPACT_AI_INTERNAL_H
#define PICO_AGENT_CODING_COMPACT_AI_INTERNAL_H

#include "services/ai/coding/compact/coding_compact.h"

/* Shared helpers between coding_compact.c and coding_compact_ai_internal.c. */

const char* coding_compact_role_literal(const char* r);
bool        coding_compact_is_cancelled(const coding_compact_options_t* opts);
void        coding_compact_init_result(coding_compact_result_t* out,
                                       coding_compact_trigger_t trigger,
                                       size_t                  n,
                                       size_t                  tok);

/* AI-message full compaction with an optional precomputed summary (see
 * coding_compact_ai_messages_impl in coding_compact_ai_internal.c). */
int coding_compact_ai_messages_impl(csilk_ai_message_t**            msgs_pptr,
                                    size_t*                         mc_ptr,
                                    const coding_compact_options_t* opts,
                                    coding_compact_result_t*        out_res,
                                    char*                           precomputed_summary);

#endif /* PICO_AGENT_CODING_COMPACT_AI_INTERNAL_H */