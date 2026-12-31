#pragma once

#include "services/ai/coding/context/coding_skills.h"

#include <stddef.h>

#define CODING_SKILL_MAX_DISCOVER    CODING_SKILL_DISCOVER_MAX
#define CODING_SKILL_MAX_READ_BYTES  32768
#define CODING_SKILL_MENTION_MAX_TOT 24576

char* coding_skills_priv_read_file_capped(const char* path, size_t max_bytes);

/**
 * @brief Length of the longest valid UTF-8 prefix of @p s fitting in @p max_bytes.
 *
 * Never returns a length that splits a multi-byte UTF-8 character or leaves a
 * truncated sequence at the end.
 */
size_t coding_skills_priv_utf8_prefix_len(const char* s, size_t max_bytes);

/**
 * @brief Copy @p src into @p dst truncated on a UTF-8 code-point boundary.
 */
void coding_skills_priv_utf8_copy(char* dst, size_t dst_cap, const char* src);
