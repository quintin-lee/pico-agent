/* coding_config_runtime.c — shared validators & runtime limits helpers. */

#include "cli/config/coding_config_runtime.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool
parse_exact_json_int_range(const csilk_json_t* v, int64_t lo, int64_t hi, int* out)
{
    if (!v || !csilk_json_is_number(v)) {
        return false;
    }
    double d = csilk_json_number_value(v);
    if (!isfinite(d) || floor(d) != d) {
        return false;
    }
    if (d < (double)lo || d > (double)hi) {
        return false;
    }
    if (out) {
        *out = (int)d;
    }
    return true;
}

static bool
parse_exact_str_int_range(const char* s, int64_t lo, int64_t hi, int* out)
{
    if (!s || !s[0]) {
        return false;
    }
    if (s[0] == ' ' || s[0] == '\t' || s[0] == '+') {
        return false;
    }
    errno = 0;
    char* end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || end == s || !end || *end != '\0') {
        return false;
    }
    if (v < lo || v > hi) {
        return false;
    }
    if (out) {
        *out = (int)v;
    }
    return true;
}

bool
pico_cfg_validate_auto_continue_json(const csilk_json_t* v)
{
    return v && csilk_json_is_bool(v);
}

bool
pico_cfg_validate_max_segments_json(const csilk_json_t* v)
{
    return parse_exact_json_int_range(v, 1, AI_CODING_MAX_SEGMENTS_LIMIT, NULL);
}

bool
pico_cfg_validate_task_timeout_sec_json(const csilk_json_t* v)
{
    return parse_exact_json_int_range(v, 0, 604800, NULL);
}

bool
pico_cfg_validate_task_token_budget_json(const csilk_json_t* v)
{
    return parse_exact_json_int_range(v, 0, INT_MAX, NULL);
}

bool
pico_cfg_validate_task_cost_budget_usd_json(const csilk_json_t* v)
{
    if (!v || !csilk_json_is_number(v)) {
        return false;
    }
    double d = csilk_json_number_value(v);
    return isfinite(d) && d >= 0.0;
}

bool
pico_cfg_parse_auto_continue_str(const char* s, bool* out)
{
    if (!s || !s[0]) {
        return false;
    }
    if (strcasecmp(s, "true") == 0 || strcmp(s, "1") == 0 || strcasecmp(s, "on") == 0) {
        if (out) {
            *out = true;
        }
        return true;
    }
    if (strcasecmp(s, "false") == 0 || strcmp(s, "0") == 0 || strcasecmp(s, "off") == 0) {
        if (out) {
            *out = false;
        }
        return true;
    }
    return false;
}

bool
pico_cfg_parse_max_segments_str(const char* s, int* out)
{
    return parse_exact_str_int_range(s, 1, AI_CODING_MAX_SEGMENTS_LIMIT, out);
}

bool
pico_cfg_parse_task_timeout_sec_str(const char* s, int* out)
{
    return parse_exact_str_int_range(s, 0, 604800, out);
}

bool
pico_cfg_parse_task_token_budget_str(const char* s, int* out)
{
    return parse_exact_str_int_range(s, 0, INT_MAX, out);
}

bool
pico_cfg_parse_image_budget_str(const char* s, size_t* out)
{
    int v = 0;
    if (!parse_exact_str_int_range(s, 0, 1000000, &v) || v < 0) {
        return false;
    }
    if (out) {
        *out = (size_t)v;
    }
    return true;
}

bool
pico_cfg_parse_task_cost_budget_usd_str(const char* s, double* out)
{
    if (!s || !s[0]) {
        return false;
    }
    if (s[0] == ' ' || s[0] == '\t' || s[0] == '+') {
        return false;
    }
    errno = 0;
    char* end = NULL;
    double d = strtod(s, &end);
    if (errno != 0 || end == s || !end || *end != '\0') {
        return false;
    }
    if (!isfinite(d) || d < 0.0) {
        return false;
    }
    if (out) {
        *out = d;
    }
    return true;
}

pico_task_limits_cfg_t
pico_coding_config_extract_task_limits(const pico_coding_config_t* cfg)
{
    pico_task_limits_cfg_t out = {0};
    if (!cfg) {
        return out;
    }
    out.auto_continue = cfg->auto_continue;
    out.max_segments = cfg->max_segments;
    out.task_timeout_sec = cfg->task_timeout_sec;
    out.task_token_budget = cfg->task_token_budget;
    out.task_cost_budget_usd = cfg->task_cost_budget_usd;
    out.max_history_images = cfg->max_history_images;
    out.max_history_image_mb = cfg->max_history_image_mb;
    return out;
}

int
pico_coding_task_effective_max_segments(const pico_task_limits_cfg_t* task_cfg)
{
    if (!task_cfg || !task_cfg->auto_continue) {
        return 1;
    }
    if (task_cfg->max_segments > 0) {
        int s = task_cfg->max_segments;
        if (s < 1) {
            return 1;
        }
        if (s > AI_CODING_MAX_SEGMENTS_LIMIT) {
            return AI_CODING_MAX_SEGMENTS_LIMIT;
        }
        return s;
    }
    return AI_CODING_DEFAULT_MAX_SEGMENTS;
}

int
pico_coding_effective_max_segments(const pico_coding_config_t* cfg)
{
    if (!cfg) {
        return 1;
    }
    pico_task_limits_cfg_t t = pico_coding_config_extract_task_limits(cfg);
    return pico_coding_task_effective_max_segments(&t);
}

int64_t
pico_coding_task_timeout_ms(int task_timeout_sec)
{
    if (task_timeout_sec <= 0) {
        return 0;
    }
    int64_t sec = (int64_t)task_timeout_sec;
    if (sec > INT64_MAX / 1000) {
        return INT64_MAX;
    }
    return sec * 1000;
}

int
pico_coding_effective_tool_budget(int max_turns, bool auto_continue, int max_segments)
{
    int64_t mt = max_turns > 0 ? (int64_t)max_turns : (int64_t)AI_CODING_DEFAULT_MAX_TURNS;
    int64_t base = (mt > INT64_MAX / 6) ? INT64_MAX : mt * 6;
    if (base < 120) {
        base = 120;
    }
    int64_t mult = (auto_continue && max_segments > 1) ? (int64_t)max_segments : 1;
    if (base > (int64_t)INT_MAX / mult) {
        return INT_MAX;
    }
    return (int)(base * mult);
}

void
pico_coding_config_apply_task_limits(ai_runtime_context_t*         rctx,
                                     int                           effective_max_turns,
                                     const pico_task_limits_cfg_t* task_cfg)
{
    if (!rctx) {
        return;
    }
    pico_task_limits_cfg_t zero = {0};
    const pico_task_limits_cfg_t* t = task_cfg ? task_cfg : &zero;
    int max_turns = effective_max_turns > 0 ? effective_max_turns : AI_CODING_DEFAULT_MAX_TURNS;
    int eff_segs = t->auto_continue ? pico_coding_task_effective_max_segments(t) : 1;

    rctx->auto_continue = t->auto_continue;
    rctx->limits.max_iterations = max_turns;
    rctx->limits.max_segments = eff_segs;
    rctx->limits.timeout_ms = pico_coding_task_timeout_ms(t->task_timeout_sec);
    rctx->limits.token_budget = t->task_token_budget > 0 ? t->task_token_budget : 0;
    rctx->limits.cost_budget =
        (isfinite(t->task_cost_budget_usd) && t->task_cost_budget_usd > 0.0)
            ? t->task_cost_budget_usd
            : 0.0;
    rctx->limits.tool_budget =
        pico_coding_effective_tool_budget(max_turns, t->auto_continue, eff_segs);
    /* Outbound image budget (JeikCode image_budget port): 0 = unlimited (the
     * default, zero-rewrite projection). */
    rctx->limits.max_history_images = t->max_history_images;
    rctx->limits.max_history_image_mb = t->max_history_image_mb;
    rctx->limits_explicit = true;
}

void
pico_coding_config_apply_runtime_limits(ai_runtime_context_t*       rctx,
                                        int                         effective_max_turns,
                                        const pico_coding_config_t* cfg)
{
    pico_task_limits_cfg_t t = pico_coding_config_extract_task_limits(cfg);
    pico_coding_config_apply_task_limits(rctx, effective_max_turns, &t);
}
