#pragma once

#include "interfaces/http/controllers/ai_memory_controller.h"
#include "common/ctx.h"
#include "common/db.h"
#include "common/response.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

static inline int64_t
mf_ai_mem_parse_id_strict(const char* s)
{
    if (!s || !s[0]) {
        return -1;
    }
    char*   end = NULL;
    int64_t val = strtoll(s, &end, 10);
    if (!end || *end != '\0' || val <= 0) {
        return -1;
    }
    return val;
}

static inline void
mf_ai_mem_respond_usecase_err(csilk_ctx_t* c, int code, const char* msg)
{
    if (code == 1002) {
        respond_bad_request(c, msg);
    } else if (code == 1001) {
        respond_unauthorized(c);
    } else {
        respond_error(c, code > 0 ? code : 500, msg);
    }
}

void api_ai_memories_vector_status_handler(csilk_ctx_t* c);
void api_ai_memories_vector_reindex_handler(csilk_ctx_t* c);
void api_ai_memories_vector_test_handler(csilk_ctx_t* c);
void api_ai_memories_vector_retry_failed_handler(csilk_ctx_t* c);
void api_ai_memories_vector_reset_collection_handler(csilk_ctx_t* c);

void api_ai_memories_approve_handler(csilk_ctx_t* c);
void api_ai_memories_restore_handler(csilk_ctx_t* c);
void api_ai_memories_batch_handler(csilk_ctx_t* c);
void api_ai_memories_export_handler(csilk_ctx_t* c);
void api_ai_memories_import_handler(csilk_ctx_t* c);
void api_ai_memories_distill_handler(csilk_ctx_t* c);
void api_ai_memories_check_stale_handler(csilk_ctx_t* c);
void api_ai_memories_consolidate_handler(csilk_ctx_t* c);

void api_budgets_list_handler(csilk_ctx_t* c);
void api_budgets_upsert_handler(csilk_ctx_t* c);
void api_budgets_delete_handler(csilk_ctx_t* c);
