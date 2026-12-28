#pragma once

#include "services/ai/coding/context/coding_skills.h"

#include <stddef.h>

#define CODING_SKILL_MAX_DISCOVER    CODING_SKILL_DISCOVER_MAX
#define CODING_SKILL_MAX_READ_BYTES  32768
#define CODING_SKILL_MENTION_MAX_TOT 24576

char* coding_skills_priv_read_file_capped(const char* path, size_t max_bytes);
