/**
 * @file tool_router.h
 * @brief Intent-based dynamic AI Tool routing and subset trimming
 */
#pragma once

#include "csilk/drivers/ai.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_TOOL_GROUP_CORE       (1u << 0)
#define AI_TOOL_GROUP_CALC       (1u << 8)
#define AI_TOOL_GROUP_WEB_NEWS   (1u << 9)
#define AI_TOOL_GROUP_META_WRITE (1u << 10)
#define AI_TOOL_GROUP_ALL        0xFFFFFFFFu

/**
 * @brief Check whether dynamic tool routing is enabled via env var (enabled by default; PICO_AGENT_AI_TOOL_ROUTING=0/false/off disables)
 */
bool ai_tool_router_is_enabled(void);

/**
 * @brief Compute the target tool group bitmask from user input
 *
 * No built-in domain default rules (fail-open when unmatched); the first call in the process lazily loads the
 * JSON rules file (path from PICO_AGENT_AI_TOOL_ROUTING_KEYWORDS / AI_TOOL_ROUTING_KEYWORDS env vars,
 * default config/ai_tool_routing.json; returns full set when file is missing or invalid).
 */
uint32_t ai_tool_router_classify_intent(const char* user_prompt, const char* runtime_context);

/**
 * @brief Inject data-driven intent rules JSON (overrides file config; parse failure leaves current rule set unchanged)
 *
 * JSON schema (see config/ai_tool_routing.sample.json for an example):
 *   { "replace_defaults": false, "rules": [
 *       { "group": "web_news" | ["calc", "web_news"] | 32, "keywords": ["search"] } ] }
 * group supports a group name (core/calc/web_news/meta_write, "all" means full AI_TOOL_GROUP_ALL),
 * a numeric bitmask value, or a mixed array.
 * When replace_defaults=true only injected rules are used (an empty rule set makes routing fall back to full set).
 *
 * @param[in] json JSON string (keywords are copied internally; caller retains original pointer ownership)
 * @return 0 on success; -1 on parse failure (current rule set preserved)
 */
int ai_tool_router_apply_rules_json(const char* json);

/**
 * @brief Load rules JSON from a file; path NULL or empty resolves the default path
 *        (PICO_AGENT_AI_TOOL_ROUTING_KEYWORDS / AI_TOOL_ROUTING_KEYWORDS env vars,
 *        default config/ai_tool_routing.json)
 * @return 0 on success; -1 if file missing/unreadable/parse failed (current rule set unchanged)
 */
int ai_tool_router_load_rules_file(const char* path);

/**
 * @brief Clear injected/loaded rules and restore defaults (for tests and runtime reload;
 *        subsequent first routing re-triggers lazy file loading)
 */
void ai_tool_router_reset_rules(void);

/**
 * @brief Filter a shallow-copy subset from the full tool list by intent (automatically keeps CORE, mcp:* and unmapped tools)
 *
 * @return newly allocated csilk_ai_tool_t array (caller only needs free() on the returned pointer, do not free
 *         internal fields), or NULL (when disabled, falling back to full AI_TOOL_GROUP_ALL, or filtered count equals full)
 */
csilk_ai_tool_t* ai_tool_router_select(const csilk_ai_tool_t* all_tools,
                                       size_t                 all_count,
                                       const char*            user_prompt,
                                       const char*            runtime_context,
                                       size_t*                out_count);

#ifdef __cplusplus
}
#endif
