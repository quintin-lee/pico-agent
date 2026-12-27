#pragma once
#include "csilk/csilk.h"
#include <stddef.h>

#define AI_ARGS_REPAIR_MAX_INPUT (512u * 1024u)
#define AI_ARGS_REPAIR_IDENT_MAX 64u

/* Last-resort extraction of simple "key: value" / "key=value" lines. */
csilk_json_t* ai_tool_args_kv_fallback(const char* raw, size_t raw_len);
