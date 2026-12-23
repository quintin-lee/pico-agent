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

#include "infrastructure/config/secret.h"
#include "csilk/csilk.h"

#include <pthread.h>
#include <stdio.h>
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

typedef struct {
    const char** keywords; /* Keyword string array (default rules point to static area, data-driven rules point to heap) */
    size_t       keyword_count;
    uint32_t     mask; /* Target group bitmask (allows AI_TOOL_GROUP_ALL) */
} rr_rule_t;

typedef struct {
    rr_rule_t* rules; /* Heap-allocated; may be 0 entries only in replace_defaults mode */
    size_t     rule_count;
    bool       replace_defaults;
} rr_set_t;

/** Data-driven rule capacity limit (prevents oversized config from bogging down the routing hot path) */
#define RR_MAX_RULES        256
#define RR_MAX_KEYWORDS     512 /* Per-rule keyword limit */
#define RR_MAX_KW_LEN       64  /* Per-keyword byte length limit */
#define RR_MAX_FILE_BYTES   (1u << 20)

static const char* const s_kw_broad[] = {
    "comprehensive", "thorough", "summary", "overall", "all", "everything", "overview", "summarize all",
};

static const char* const s_kw_web_news[] = {
    "search", "online", "news", "updates", "latest", "webpage",
    "http://", "https://", "search", "news", "fetch",
};

static const rr_rule_t s_default_rules[] = {
    { (const char**)s_kw_web_news, sizeof(s_kw_web_news) / sizeof(s_kw_web_news[0]),
      AI_TOOL_GROUP_WEB_NEWS },
};

/* Data-driven rule state: published rr_set_t contents are immutable; replacement/clearing only happens under lock */
static pthread_mutex_t s_rules_lock    = PTHREAD_MUTEX_INITIALIZER;
static rr_set_t*       s_loaded_set    = NULL;
static bool            s_rules_settled = false; /* File load attempt completed (success/failure), no retry */

static bool      rr_parse_group_value(const csilk_json_t* value, uint32_t* out_mask);
static void      rr_rules_ensure_file_loaded(void);

/* ==================================================================== */
/* Data-driven rules: JSON parsing / installation / lazy file loading                          */
/* ==================================================================== */

static void
rr_set_free(rr_set_t* set)
{
    if (set == NULL) {
        return;
    }
    for (size_t i = 0; i < set->rule_count; i++) {
        const char** kws = set->rules[i].keywords;
        for (size_t j = 0; j < set->rules[i].keyword_count; j++) {
            free((void*)kws[j]);
        }
        free(kws);
    }
    free(set->rules);
    free(set);
}

/**
 * @brief Parse rules JSON into a heap-allocated rr_set_t (returns NULL on parse failure or all-empty merge rules)
 */
static rr_set_t*
rr_set_from_json(const char* json)
{
    if (json == NULL || json[0] == '\0') {
        return NULL;
    }
    csilk_json_t* root = csilk_json_parse(json);
    if (root == NULL || !csilk_json_is_object(root)) {
        csilk_json_free(root);
        return NULL;
    }

    bool replace_defaults = false;
    const csilk_json_t* rep = csilk_json_get(root, "replace_defaults");
    if (rep != NULL && csilk_json_is_bool(rep)) {
        replace_defaults = csilk_json_bool_value(rep);
    }

    const csilk_json_t* rules_arr = csilk_json_get(root, "rules");
    if (rules_arr == NULL || !csilk_json_is_array(rules_arr)) {
        csilk_json_free(root);
        return NULL;
    }
    int total = csilk_json_array_size(rules_arr);
    if (total < 0 || total > RR_MAX_RULES) {
        csilk_json_free(root);
        return NULL;
    }

    rr_set_t* set = (rr_set_t*)calloc(1, sizeof(rr_set_t));
    if (set == NULL) {
        csilk_json_free(root);
        return NULL;
    }
    set->replace_defaults = replace_defaults;
    set->rules = (rr_rule_t*)calloc(total > 0 ? (size_t)total : 1, sizeof(rr_rule_t));
    if (set->rules == NULL) {
        csilk_json_free(root);
        free(set);
        return NULL;
    }

    for (int i = 0; i < total; i++) {
        const csilk_json_t* rule = csilk_json_array_get(rules_arr, (size_t)i);
        if (rule == NULL || !csilk_json_is_object(rule)) {
            continue;
        }
        uint32_t mask = 0;
        if (!rr_parse_group_value(csilk_json_get(rule, "group"), &mask)) {
            continue;
        }
        const csilk_json_t* kw_arr = csilk_json_get(rule, "keywords");
        if (kw_arr == NULL || !csilk_json_is_array(kw_arr)) {
            continue;
        }
        int kw_total = csilk_json_array_size(kw_arr);
        if (kw_total <= 0 || kw_total > RR_MAX_KEYWORDS) {
            continue;
        }
        const char** kws = (const char**)calloc((size_t)kw_total, sizeof(const char*));
        if (kws == NULL) {
            goto oom;
        }
        size_t kw_kept = 0;
        for (int j = 0; j < kw_total; j++) {
            const csilk_json_t* item = csilk_json_array_get(kw_arr, (size_t)j);
            const char*         s = item ? csilk_json_string_value(item) : NULL;
            if (s == NULL || s[0] == '\0' || strlen(s) > RR_MAX_KW_LEN) {
                continue;
            }
            char* dup = strdup(s);
            if (dup == NULL) {
                for (size_t k = 0; k < kw_kept; k++) {
                    free((void*)kws[k]);
                }
                free(kws);
                goto oom;
            }
            kws[kw_kept++] = (const char*)dup;
        }
        if (kw_kept == 0) {
            free(kws);
            continue;
        }
        set->rules[set->rule_count].keywords      = kws;
        set->rules[set->rule_count].keyword_count = kw_kept;
        set->rules[set->rule_count].mask          = mask;
        set->rule_count++;
    }

    if (set->rule_count == 0 && !replace_defaults) {
        /* Empty merge rules are equivalent to built-in defaults, not activated */
        rr_set_free(set);
        csilk_json_free(root);
        return NULL;
    }
    csilk_json_free(root);
    return set;

oom:
    csilk_json_free(root);
    rr_set_free(set);
    return NULL;
}

/**
 * @brief Publish a new rule set (frees the replaced old set; caller need not hold lock)
 */
static void
rr_install_set(rr_set_t* new_set)
{
    rr_set_t* old = NULL;
    pthread_mutex_lock(&s_rules_lock);
    old          = s_loaded_set;
    s_loaded_set = new_set;
    s_rules_settled = true;
    pthread_mutex_unlock(&s_rules_lock);
    rr_set_free(old);
}

int
ai_tool_router_apply_rules_json(const char* json)
{
    rr_set_t* set = rr_set_from_json(json);
    if (set == NULL) {
        return -1;
    }
    rr_install_set(set);
    return 0;
}

int
ai_tool_router_load_rules_file(const char* path)
{
    char path_buf[4096];
    if (path == NULL || path[0] == '\0') {
        path = config_env_get("AI_TOOL_ROUTING_KEYWORDS", path_buf, sizeof(path_buf),
                              "config/ai_tool_routing.json");
    }
    if (path == NULL || path[0] == '\0') {
        return -1;
    }

    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return -1; /* File missing: default install does not ship a rules file, silently keeps built-in defaults */
    }
    char* buf = (char*)malloc(RR_MAX_FILE_BYTES + 1);
    if (buf == NULL) {
        fclose(f);
        return -1;
    }
    size_t n = fread(buf, 1, RR_MAX_FILE_BYTES, f);
    bool   truncated = (n == RR_MAX_FILE_BYTES) && !feof(f);
    int    err = ferror(f) ? 1 : 0;
    fclose(f);
    buf[n] = '\0';
    if (err || truncated || n == 0) {
        free(buf);
        return -1;
    }

    rr_set_t* set = rr_set_from_json(buf);
    free(buf);
    if (set == NULL) {
        fprintf(stderr, "[tool_router] Failed to parse rules file, using built-in default rules: %s\n", path);
        return -1;
    }
    rr_install_set(set);
    return 0;
}

void
ai_tool_router_reset_rules(void)
{
    rr_set_t* old = NULL;
    pthread_mutex_lock(&s_rules_lock);
    old            = s_loaded_set;
    s_loaded_set   = NULL;
    s_rules_settled = false;
    pthread_mutex_unlock(&s_rules_lock);
    rr_set_free(old);
}

/**
 * @brief Lazily load an external rules file on first routing (missing/invalid file keeps built-in defaults)
 */
static void
rr_rules_ensure_file_loaded(void)
{
    if (ai_tool_router_load_rules_file(NULL) == 0) {
        return;
    }
    pthread_mutex_lock(&s_rules_lock);
    if (s_loaded_set == NULL) {
        s_rules_settled = true; /* Avoid disk IO on every routing call */
    }
    pthread_mutex_unlock(&s_rules_lock);
}

/* ==================================================================== */
/* Keyword matching and group resolution                                                    */
/* ==================================================================== */

static uint32_t
rr_group_name_mask(const char* name)
{
    static const struct {
        const char* name;
        uint32_t    mask;
    } s_names[] = {
        { "core", AI_TOOL_GROUP_CORE },
        { "calc", AI_TOOL_GROUP_CALC },
        { "web_news", AI_TOOL_GROUP_WEB_NEWS },
        { "meta_write", AI_TOOL_GROUP_META_WRITE },
        { "all", AI_TOOL_GROUP_ALL },
    };
    if (name == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(s_names) / sizeof(s_names[0]); i++) {
        if (strcasecmp(name, s_names[i].name) == 0) {
            return s_names[i].mask;
        }
    }
    return 0;
}

static bool
rr_parse_group_value(const csilk_json_t* value, uint32_t* out_mask)
{
    if (value == NULL || out_mask == NULL) {
        return false;
    }
    if (csilk_json_is_string(value)) {
        uint32_t m = rr_group_name_mask(csilk_json_string_value(value));
        if (m == 0) {
            return false;
        }
        *out_mask = m;
        return true;
    }
    if (csilk_json_is_number(value)) {
        double d = csilk_json_number_value(value);
        if (d < 1.0 || d > (double)0xFFFFFFFFu) {
            return false;
        }
        *out_mask = (uint32_t)d;
        return true;
    }
    if (csilk_json_is_array(value)) {
        int n = csilk_json_array_size(value);
        if (n <= 0) {
            return false;
        }
        uint32_t m = 0;
        for (int i = 0; i < n; i++) {
            uint32_t mi = 0;
            if (!rr_parse_group_value(csilk_json_array_get(value, (size_t)i), &mi)) {
                return false;
            }
            m |= mi;
        }
        if (m == 0) {
            return false;
        }
        *out_mask = m;
        return true;
    }
    return false;
}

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

    rr_set_t* loaded   = NULL;
    bool     replace  = false;

    pthread_mutex_lock(&s_rules_lock);
    if (s_loaded_set == NULL && !s_rules_settled) {
        /* File loading involves disk IO and JSON parsing, not performed under lock */
        pthread_mutex_unlock(&s_rules_lock);
        rr_rules_ensure_file_loaded();
        pthread_mutex_lock(&s_rules_lock);
    }
    loaded = s_loaded_set;
    if (loaded != NULL) {
        replace = loaded->replace_defaults;
    }

    uint32_t matched_bits = 0;

    if (!replace) {
        /* Built-in broad rule: strictly consistent with historical behavior - matches only user_prompt, full set on hit */
        if (matches_any_keyword(user_prompt,
                                (const char* const*)s_kw_broad,
                                sizeof(s_kw_broad) / sizeof(s_kw_broad[0]))) {
            pthread_mutex_unlock(&s_rules_lock);
            return AI_TOOL_GROUP_ALL;
        }
        size_t def_n = sizeof(s_default_rules) / sizeof(s_default_rules[0]);
        for (size_t i = 0; i < def_n; i++) {
            const rr_rule_t* r = &s_default_rules[i];
            if (matches_any_keyword(user_prompt, r->keywords, r->keyword_count) ||
                matches_any_keyword(runtime_context, r->keywords, r->keyword_count)) {
                matched_bits |= r->mask;
            }
        }
    }

    if (loaded != NULL) {
        for (size_t i = 0; i < loaded->rule_count; i++) {
            const rr_rule_t* r = &loaded->rules[i];
            if (matches_any_keyword(user_prompt, r->keywords, r->keyword_count) ||
                matches_any_keyword(runtime_context, r->keywords, r->keyword_count)) {
                matched_bits |= r->mask;
            }
        }
    }

    pthread_mutex_unlock(&s_rules_lock);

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
