/**
 * @file repository.h
 * @brief AI domain repository contract interface (Domain AI Repository Interface) - pico-agent compact edition
 *
 * Only retains generic contracts related to AI sessions/messages/draft execution markers;
 * domain-specific business queries are extended by each host platform.
 */

#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Mark the latest assistant message containing draft_token as executed (rewrites content/tool_calls status)
 * @return 0 on success (including no-op when message not found); -1 on invalid parameters
 */
int mf_ai_repo_mark_draft_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token);
