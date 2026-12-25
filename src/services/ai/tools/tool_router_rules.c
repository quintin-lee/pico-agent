#include "services/ai/tools/tool_router_priv.h"
#include "infrastructure/config/secret.h"
#include "csilk/csilk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/** Data-driven rule capacity limit (prevents oversized config from bogging down the routing hot path) */
#define RR_MAX_RULES      256
#define RR_MAX_KEYWORDS   512 /* Per-rule keyword limit */
#define RR_MAX_KW_LEN     64  /* Per-keyword byte length limit */
#define RR_MAX_FILE_BYTES (1u << 20)

pthread_mutex_t         tool_router_priv_rules_lock = PTHREAD_MUTEX_INITIALIZER;
tool_router_priv_set_t* tool_router_priv_loaded_set = NULL;
bool                    tool_router_priv_rules_settled = false; /* File load attempt completed (success/failure), no retry */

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

static void
rr_set_free(tool_router_priv_set_t* set)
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
 * @brief Parse rules JSON into a heap-allocated tool_router_priv_set_t (returns NULL on parse failure or all-empty merge rules)
 */
static tool_router_priv_set_t*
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

    tool_router_priv_set_t* set = (tool_router_priv_set_t*)calloc(1, sizeof(tool_router_priv_set_t));
    if (set == NULL) {
        csilk_json_free(root);
        return NULL;
    }
    set->replace_defaults = replace_defaults;
    set->rules = (tool_router_priv_rule_t*)calloc(total > 0 ? (size_t)total : 1,
                                                  sizeof(tool_router_priv_rule_t));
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
rr_install_set(tool_router_priv_set_t* new_set)
{
    tool_router_priv_set_t* old = NULL;
    pthread_mutex_lock(&tool_router_priv_rules_lock);
    old                            = tool_router_priv_loaded_set;
    tool_router_priv_loaded_set    = new_set;
    tool_router_priv_rules_settled = true;
    pthread_mutex_unlock(&tool_router_priv_rules_lock);
    rr_set_free(old);
}

int
ai_tool_router_apply_rules_json(const char* json)
{
    tool_router_priv_set_t* set = rr_set_from_json(json);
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

    tool_router_priv_set_t* set = rr_set_from_json(buf);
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
    tool_router_priv_set_t* old = NULL;
    pthread_mutex_lock(&tool_router_priv_rules_lock);
    old                            = tool_router_priv_loaded_set;
    tool_router_priv_loaded_set    = NULL;
    tool_router_priv_rules_settled = false;
    pthread_mutex_unlock(&tool_router_priv_rules_lock);
    rr_set_free(old);
}

/**
 * @brief Lazily load an external rules file on first routing (missing/invalid file keeps built-in defaults)
 */
void
tool_router_priv_rules_ensure_file_loaded(void)
{
    if (ai_tool_router_load_rules_file(NULL) == 0) {
        return;
    }
    pthread_mutex_lock(&tool_router_priv_rules_lock);
    if (tool_router_priv_loaded_set == NULL) {
        tool_router_priv_rules_settled = true; /* Avoid disk IO on every routing call */
    }
    pthread_mutex_unlock(&tool_router_priv_rules_lock);
}
