#pragma once

#include "services/ai/memory/vector_store.h"
#include <stddef.h>
#include <stdint.h>

int qdrant_search_filtered(const ai_vector_config_t* cfg,
                           const float*              vec,
                           size_t                    dim,
                           int64_t                   user_id,
                           int64_t                   ledger_id,
                           int                       limit,
                           float                     min_score,
                           mf_vector_hit_t*          out_hits,
                           size_t                    max_hits,
                           size_t*                   out_count,
                           char*                     err_buf,
                           size_t                    err_sz);

int qdrant_search_sessions(const ai_vector_config_t* cfg,
                           const float*              vec,
                           size_t                    dim,
                           int64_t                   user_id,
                           int64_t                   exclude_session_id,
                           int                       limit,
                           float                     min_score,
                           mf_vector_hit_t*          out_hits,
                           size_t                    max_hits,
                           size_t*                   out_count,
                           char*                     err_buf,
                           size_t                    err_sz);
