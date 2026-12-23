/**
 * @file memory_distill_internal.h
 * @brief Shared internal helpers for memory_distill (UTF-8-safe truncation and candidate memory persistence)
 */
#pragma once
#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stddef.h>
#include <stdint.h>

void mf_memory_distill_utf8_copy_safe(char* dst, size_t dst_sz, const char* src, size_t max_bytes);

void mf_memory_distill_flush_items(csilk_db_pool_t*               pool,
                                   int64_t             user_id,
                                   int64_t             session_id,
                                   const csilk_json_t* items);
