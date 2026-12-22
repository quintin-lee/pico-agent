#pragma once

#include "infrastructure/repositories/ai_memory_repo_impl.h"
#include "common/db.h"
#include "common/sql_builder.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MEMORY_SELECT_COLS                                                                         \
    "SELECT id, user_id, ledger_id, kind, memory_key, title, content, source, "                    \
    "pinned, enabled, status, locked, expires_at, source_session_id, hit_count, "                  \
    "last_hit_at, embedding_model, embedding_dim, linked_entity_type, linked_entity_id, "          \
    "stale_reason, archive_reason, merged_into_id, created_at, updated_at "

static inline void
mf_ai_mem_fmt_i64(int64_t v, char out[static 32])
{
    snprintf(out, 32, "%lld", (long long)v);
}

static inline bool
mf_ai_mem_is_valid_kind(const char* kind)
{
    return kind && (strcmp(kind, "profile") == 0 || strcmp(kind, "preference") == 0 ||
                    strcmp(kind, "rule") == 0 || strcmp(kind, "fact") == 0);
}

static inline bool
mf_ai_mem_is_valid_status(const char* status)
{
    return status && (strcmp(status, "active") == 0 || strcmp(status, "candidate") == 0 ||
                      strcmp(status, "archived") == 0);
}

static inline void
mf_ai_mem_local_today_str(char out[static 16])
{
    time_t    now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (strftime(out, 16, "%Y-%m-%d", &tm_now) == 0) {
        out[0] = '\0';
    }
}
