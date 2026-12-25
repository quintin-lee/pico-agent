/**
 * @file tool_router.c
 * @brief Intent-classification-based dynamic AI Tool routing and subset filtering implementation
 *
 * The intent keyword table supports data-driven extension (no built-in domain default rules; fail-open full set
 * when no rule matches):
 *  - The service process lazily loads the JSON rules file on first routing: path taken from
 *    PICO_AGENT_AI_TOOL_ROUTING_KEYWORDS / AI_TOOL_ROUTING_KEYWORDS env vars,
 *    defaulting to config/ai_tool_routing.json (missing or invalid file keeps the full set, no runtime impact);
 *  - Host programs/tests may inject rules directly via ai_tool_router_apply_rules_json();
 *  - Example and schema in config/ai_tool_routing.sample.json.
 *
 * Rule JSON schema:
 *   {
 *     "replace_defaults": false,
 *     "rules": [
 *       { "group": "web_news", "keywords": ["search", "news"] },
 *       { "group": ["calc", "web_news"], "keywords": ["calculate"] },
 *       { "group": 32, "keywords": [...] },
 *       { "group": "all", "keywords": ["summary"] }
 *     ]
 *   }
 *   group values: group name (core/calc/web_news/meta_write, "all" means full
 *   AI_TOOL_GROUP_ALL), numeric bitmask (AI_TOOL_GROUP_* constants in tool_router.h),
 *   or a mixed array of the above.
 */

#include "services/ai/tools/tool_router.h"
#include "services/ai/tools/tool_router_priv.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ==================================================================== */
/* Tool name -> group bitmask mapping table (compile-time constants; unmapped tools fail-open and are kept)      */
/* ==================================================================== */

typedef struct {
    const char* name;
    uint32_t    groups;
} tool_group_entry_t;

static const tool_group_entry_t s_tool_groups[] = {
    /* CORE */
    {"get_current_time", AI_TOOL_GROUP_CORE},
    {"calculate_date_range", AI_TOOL_GROUP_CORE},
    {"list_user_memories", AI_TOOL_GROUP_CORE},
    {"save_user_memory", AI_TOOL_GROUP_CORE},
    {"delete_user_memory", AI_TOOL_GROUP_CORE},
    {"search_past_sessions", AI_TOOL_GROUP_CORE},
    {"list_skills", AI_TOOL_GROUP_CORE},
    {"use_skill", AI_TOOL_GROUP_CORE},

    /* WEB_NEWS */
    {"web_search", AI_TOOL_GROUP_WEB_NEWS},
    {"fetch_webpage", AI_TOOL_GROUP_WEB_NEWS},
};

/* ==================================================================== */
/* Built-in intent rules (compile-time fallback defaults, always available)                              */
/* ==================================================================== */

static const char* const s_kw_broad[] = {
    "comprehensive", "thorough", "summary", "overall", "all", "everything", "overview", "summarize all",
};

static const char* const s_kw_web_news[] = {
    "search", "online", "news", "updates", "latest", "webpage",
    "http://", "https://", "search", "news", "fetch",
};

static const tool_router_priv_rule_t s_default_rules[] = {
    { (const char**)s_kw_web_news, sizeof(s_kw_web_news) / sizeof(s_kw_web_news[0]),
      AI_TOOL_GROUP_WEB_NEWS },
};

/* ==================================================================== */
/* Keyword matching and group resolution                                                    */
/* ==================================================================== */

static bool
contains_ci(const char* haystack, const char* needle)
{
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char* p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static bool
matches_any_keyword(const char* text, const char* const* keywords, size_t count)
{
    if (!text || !text[0]) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (contains_ci(text, keywords[i])) {
            return true;
        }
    }
    return false;
}

static uint32_t
lookup_tool_groups(const char* name)
{
    if (!name || !name[0]) {
        return AI_TOOL_GROUP_ALL; /* fail-open */
    }
    if (strncmp(name, "mcp:", 4) == 0 || strncmp(name, "mcp__", 5) == 0 ||
        strncmp(name, "mcp_local__", 11) == 0 || strncmp(name, "mcp_local:", 10) == 0) {
        return AI_TOOL_GROUP_CORE; /* Always keep external/local MCP tools */
    }
    size_t n = sizeof(s_tool_groups) / sizeof(s_tool_groups[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(s_tool_groups[i].name, name) == 0) {
            return s_tool_groups[i].groups;
        }
    }
    return AI_TOOL_GROUP_ALL; /* Unmapped new tools fail-open */
}

/* ==================================================================== */
/* Public API                                                              */
/* ==================================================================== */

bool
ai_tool_router_is_enabled(void)
{
    const char* env = getenv("PICO_AGENT_AI_TOOL_ROUTING");
    if (!env || !env[0]) {
        return true;
    }
    if (strcmp(env, "0") == 0 || strcasecmp(env, "false") == 0 || strcasecmp(env, "off") == 0) {
        return false;
    }
    return true;
}

uint32_t
ai_tool_router_classify_intent(const char* user_prompt, const char* runtime_context)
{
    if (!user_prompt || !user_prompt[0]) {
        return AI_TOOL_GROUP_ALL;
    }

    tool_router_priv_set_t* loaded  = NULL;
    bool                    replace = false;

    pthread_mutex_lock(&tool_router_priv_rules_lock);
    if (tool_router_priv_loaded_set == NULL && !tool_router_priv_rules_settled) {
        /* File loading involves disk IO and JSON parsing, not performed under lock */
        pthread_mutex_unlock(&tool_router_priv_rules_lock);
        tool_router_priv_rules_ensure_file_loaded();
        pthread_mutex_lock(&tool_router_priv_rules_lock);
    }
    loaded = tool_router_priv_loaded_set;
    if (loaded != NULL) {
        replace = loaded->replace_defaults;
    }

    uint32_t matched_bits = 0;

    if (!replace) {
        /* Built-in broad rule: strictly consistent with historical behavior - matches only user_prompt, full set on hit */
        if (matches_any_keyword(user_prompt,
                                (const char* const*)s_kw_broad,
                                sizeof(s_kw_broad) / sizeof(s_kw_broad[0]))) {
            pthread_mutex_unlock(&tool_router_priv_rules_lock);
            return AI_TOOL_GROUP_ALL;
        }
        size_t def_n = sizeof(s_default_rules) / sizeof(s_default_rules[0]);
        for (size_t i = 0; i < def_n; i++) {
            const tool_router_priv_rule_t* r = &s_default_rules[i];
            if (matches_any_keyword(user_prompt, r->keywords, r->keyword_count) ||
                matches_any_keyword(runtime_context, r->keywords, r->keyword_count)) {
                matched_bits |= r->mask;
            }
        }
    }

    if (loaded != NULL) {
        for (size_t i = 0; i < loaded->rule_count; i++) {
            const tool_router_priv_rule_t* r = &loaded->rules[i];
            if (matches_any_keyword(user_prompt, r->keywords, r->keyword_count) ||
                matches_any_keyword(runtime_context, r->keywords, r->keyword_count)) {
                matched_bits |= r->mask;
            }
        }
    }

    pthread_mutex_unlock(&tool_router_priv_rules_lock);

    if (matched_bits == 0) {
        return AI_TOOL_GROUP_ALL;
    }
    return AI_TOOL_GROUP_CORE | matched_bits;
}

csilk_ai_tool_t*
ai_tool_router_select(const csilk_ai_tool_t* all_tools,
                      size_t                 all_count,
                      const char*            user_prompt,
                      const char*            runtime_context,
                      size_t*                out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    if (!all_tools || all_count == 0 || !ai_tool_router_is_enabled()) {
        return NULL;
    }

    uint32_t active_mask = ai_tool_router_classify_intent(user_prompt, runtime_context);
    if (active_mask == AI_TOOL_GROUP_ALL) {
        return NULL;
    }

    size_t kept = 0;
    for (size_t i = 0; i < all_count; i++) {
        uint32_t g = lookup_tool_groups(all_tools[i].function.name);
        if ((g & active_mask) != 0) {
            kept++;
        }
    }

    if (kept == 0 || kept == all_count) {
        return NULL;
    }

    csilk_ai_tool_t* subset = (csilk_ai_tool_t*)malloc(sizeof(csilk_ai_tool_t) * kept);
    if (!subset) {
        return NULL;
    }

    size_t idx = 0;
    for (size_t i = 0; i < all_count; i++) {
        uint32_t g = lookup_tool_groups(all_tools[i].function.name);
        if ((g & active_mask) != 0) {
            subset[idx++] = all_tools[i];
        }
    }

    if (out_count) {
        *out_count = idx;
    }
    return subset;
}
