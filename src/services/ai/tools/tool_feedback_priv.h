#pragma once
#include <stddef.h>

/* Internal helpers shared between tool_feedback.c and tool_feedback_path.c. */

/** Bounded case-insensitive name similarity score (lower = closer), -1 = no match. */
int ai_tool_feedback_name_score(const char* base, const char* entry);

/** Bounded case-insensitive Levenshtein distance (limit + 1 when farther). */
int ai_tool_feedback_levenshtein_ci(const char* a, const char* b, int limit);

/** Suggestion string capacity helper. */
size_t ai_tool_feedback_suggestions_cap(const char* lead, const char* req);
