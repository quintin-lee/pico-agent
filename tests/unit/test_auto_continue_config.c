#include "cli/config/coding_config.h"
#include "cli/config/coding_config_priv.h"
#include "cli/config/coding_config_runtime.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/limits.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
mkdir_p(const char* path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void
write_text_file(const char* path, const char* content)
{
    FILE* f = fopen(path, "wb");
    assert(f != NULL);
    size_t n = strlen(content);
    assert(fwrite(content, 1, n, f) == n);
    fclose(f);
}

static char*
read_text_file(const char* path)
{
    FILE* f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    assert(sz >= 0);
    fseek(f, 0, SEEK_SET);
    char* buf = malloc((size_t)sz + 1);
    assert(buf != NULL);
    if (sz > 0) {
        assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    }
    buf[sz] = '\0';
    fclose(f);
    return buf;
}

static void
test_defaults_and_constants(void)
{
    assert(AI_CODING_DEFAULT_MAX_SEGMENTS == 10);
    assert(AI_CODING_MAX_SEGMENTS_LIMIT == 100);

    char tmpl[] = "/tmp/pico-ac-cfg-XXXXXX";
    char* base = mkdtemp(tmpl);
    assert(base != NULL);

    char home[PATH_MAX];
    char ws[PATH_MAX];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(ws, sizeof(ws), "%s/ws", base);
    mkdir_p(home);
    mkdir_p(ws);
    setenv("PICO_AGENT_HOME", home, 1);

    pico_coding_config_t cfg;
    pico_coding_config_load(ws, NULL, &cfg);
    assert(cfg.auto_continue == false);
    assert(cfg.max_segments == 0);
    assert(cfg.task_timeout_sec == 0);
    assert(cfg.task_token_budget == 0);
    assert(cfg.task_cost_budget_usd == 0.0);
}

static void
test_layer_precedence(void)
{
    char tmpl[] = "/tmp/pico-ac-layer-XXXXXX";
    char* base = mkdtemp(tmpl);
    assert(base != NULL);

    char home[PATH_MAX];
    char ws[PATH_MAX];
    char ws_cfg_dir[PATH_MAX + 32];
    char p_home[PATH_MAX + 32];
    char p_ws[PATH_MAX + 64];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(ws, sizeof(ws), "%s/ws", base);
    snprintf(ws_cfg_dir, sizeof(ws_cfg_dir), "%s/.pico-agent", ws);
    mkdir_p(home);
    mkdir_p(ws_cfg_dir);
    snprintf(p_home, sizeof(p_home), "%s/config.json", home);
    snprintf(p_ws, sizeof(p_ws), "%s/config.json", ws_cfg_dir);

    write_text_file(p_home,
                    "{\n"
                    "  \"auto_continue\": true,\n"
                    "  \"max_segments\": 5,\n"
                    "  \"task_timeout_sec\": 300,\n"
                    "  \"task_token_budget\": 50000,\n"
                    "  \"task_cost_budget_usd\": 1.25\n"
                    "}\n");
    write_text_file(p_ws,
                    "{\n"
                    "  \"max_segments\": 20,\n"
                    "  \"task_cost_budget_usd\": 2.5\n"
                    "}\n");

    setenv("PICO_AGENT_HOME", home, 1);
    pico_coding_config_t cfg;
    pico_coding_config_load(ws, NULL, &cfg);
    assert(cfg.auto_continue == true);
    assert(cfg.max_segments == 20);
    assert(cfg.task_timeout_sec == 300);
    assert(cfg.task_token_budget == 50000);
    assert(fabs(cfg.task_cost_budget_usd - 2.5) < 1e-9);
}

static int
validate_json_str(const char* json)
{
    csilk_json_t* obj = csilk_json_parse(json);
    assert(obj != NULL);
    char err[256] = {0};
    int rc = pico_cfg_validate_config_layer_strict(obj, "test.json", err, sizeof(err));
    csilk_json_free(obj);
    return rc;
}

static void
test_strict_validation(void)
{
    /* Reject invalid values */
    assert(validate_json_str("{\"max_segments\": 0}") != 0);
    assert(validate_json_str("{\"max_segments\": 101}") != 0);
    assert(validate_json_str("{\"max_segments\": 1.5}") != 0);
    assert(validate_json_str("{\"max_segments\": \"5\"}") != 0);
    assert(validate_json_str("{\"task_timeout_sec\": 604801}") != 0);
    assert(validate_json_str("{\"task_timeout_sec\": -1}") != 0);
    assert(validate_json_str("{\"task_timeout_sec\": 1.5}") != 0);
    assert(validate_json_str("{\"task_token_budget\": -5}") != 0);
    assert(validate_json_str("{\"task_token_budget\": 2.25}") != 0);
    assert(validate_json_str("{\"task_cost_budget_usd\": -0.5}") != 0);
    assert(validate_json_str("{\"task_cost_budget_usd\": \"abc\"}") != 0);
    assert(validate_json_str("{\"task_cost_budget_usd\": true}") != 0);
    assert(validate_json_str("{\"auto_continue\": \"yes\"}") != 0);
    assert(validate_json_str("{\"auto_continue\": 1}") != 0);

    /* Accept boundaries */
    assert(validate_json_str("{\"max_segments\": 1}") == 0);
    assert(validate_json_str("{\"max_segments\": 100}") == 0);
    assert(validate_json_str("{\"task_timeout_sec\": 0}") == 0);
    assert(validate_json_str("{\"task_timeout_sec\": 604800}") == 0);
    assert(validate_json_str("{\"task_token_budget\": 0}") == 0);
    assert(validate_json_str("{\"task_cost_budget_usd\": 0}") == 0);
    assert(validate_json_str("{\"task_cost_budget_usd\": 0.75}") == 0);
    assert(validate_json_str("{\"auto_continue\": true}") == 0);
    assert(validate_json_str("{\"auto_continue\": false}") == 0);
}

static void
test_overrides(void)
{
    pico_coding_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    const char* trues[] = {"auto_continue=true", "auto_continue=TRUE", "auto_continue=1",
                           "auto_continue=on", "auto_continue=ON"};
    for (size_t i = 0; i < sizeof(trues) / sizeof(trues[0]); i++) {
        cfg.auto_continue = false;
        assert(pico_coding_config_apply_override(&cfg, trues[i]) == 0);
        assert(cfg.auto_continue == true);
    }
    const char* falses[] = {"auto_continue=false", "auto_continue=FALSE", "auto_continue=0",
                            "auto_continue=off", "auto_continue=OFF"};
    for (size_t i = 0; i < sizeof(falses) / sizeof(falses[0]); i++) {
        cfg.auto_continue = true;
        assert(pico_coding_config_apply_override(&cfg, falses[i]) == 0);
        assert(cfg.auto_continue == false);
    }

    cfg.auto_continue = true;
    cfg.max_segments = 7;
    cfg.task_timeout_sec = 42;
    cfg.task_token_budget = 1234;
    cfg.task_cost_budget_usd = 3.5;

    assert(pico_coding_config_apply_override(&cfg, "auto_continue=yes") != 0);
    assert(cfg.auto_continue == true);
    assert(pico_coding_config_apply_override(&cfg, "max_segments=101") != 0);
    assert(pico_coding_config_apply_override(&cfg, "max_segments=5x") != 0);
    assert(pico_coding_config_apply_override(&cfg, "max_segments=0") != 0);
    assert(cfg.max_segments == 7);
    assert(pico_coding_config_apply_override(&cfg, "task_timeout_sec=604801") != 0);
    assert(pico_coding_config_apply_override(&cfg, "task_timeout_sec=-1") != 0);
    assert(cfg.task_timeout_sec == 42);
    assert(pico_coding_config_apply_override(&cfg, "task_token_budget=-1") != 0);
    assert(cfg.task_token_budget == 1234);
    assert(pico_coding_config_apply_override(&cfg, "task_cost_budget_usd=abc") != 0);
    assert(pico_coding_config_apply_override(&cfg, "task_cost_budget_usd=-1") != 0);
    assert(pico_coding_config_apply_override(&cfg, "task_cost_budget_usd=NaN") != 0);
    assert(pico_coding_config_apply_override(&cfg, "task_cost_budget_usd=inf") != 0);
    assert(fabs(cfg.task_cost_budget_usd - 3.5) < 1e-9);

    assert(pico_coding_config_apply_override(&cfg, "max_segments=15") == 0);
    assert(cfg.max_segments == 15);
    assert(pico_coding_config_apply_override(&cfg, "task_timeout_sec=604800") == 0);
    assert(cfg.task_timeout_sec == 604800);
    assert(pico_coding_config_apply_override(&cfg, "task_token_budget=32768") == 0);
    assert(cfg.task_token_budget == 32768);
    assert(pico_coding_config_apply_override(&cfg, "task_cost_budget_usd=1.75") == 0);
    assert(fabs(cfg.task_cost_budget_usd - 1.75) < 1e-9);
}

static void
test_store_set_key_typed(void)
{
    char tmpl[] = "/tmp/pico-ac-store-XXXXXX";
    char* base = mkdtemp(tmpl);
    assert(base != NULL);
    setenv("PICO_AGENT_HOME", base, 1);

    char cfg_path[PATH_MAX];
    snprintf(cfg_path, sizeof(cfg_path), "%s/config.json", base);
    char err[256] = {0};

    assert(pico_coding_config_set_key("max_segments", "7", false, NULL, err, sizeof(err)) == 0);
    assert(pico_coding_config_set_key("auto_continue", "true", false, NULL, err, sizeof(err)) == 0);
    assert(pico_coding_config_set_key("task_timeout_sec", "120", false, NULL, err, sizeof(err)) == 0);
    assert(pico_coding_config_set_key("task_token_budget", "32768", false, NULL, err, sizeof(err)) == 0);
    assert(pico_coding_config_set_key("task_cost_budget_usd", "0.5", false, NULL, err, sizeof(err)) == 0);

    char* raw = read_text_file(cfg_path);
    assert(strstr(raw, "\"max_segments\": 7") != NULL || strstr(raw, "\"max_segments\":7") != NULL);
    assert(strstr(raw, "\"max_segments\": \"7\"") == NULL);
    assert(strstr(raw, "\"auto_continue\": true") != NULL || strstr(raw, "\"auto_continue\":true") != NULL);
    assert(strstr(raw, "\"auto_continue\": \"true\"") == NULL);

    csilk_json_t* doc = csilk_json_parse(raw);
    assert(doc != NULL);
    assert(csilk_json_is_number(csilk_json_get(doc, "max_segments")));
    assert(csilk_json_is_bool(csilk_json_get(doc, "auto_continue")));
    assert(csilk_json_is_number(csilk_json_get(doc, "task_timeout_sec")));
    assert(csilk_json_is_number(csilk_json_get(doc, "task_token_budget")));
    assert(csilk_json_is_number(csilk_json_get(doc, "task_cost_budget_usd")));
    csilk_json_free(doc);

    /* Invalid set must fail and leave bytes unchanged */
    assert(pico_coding_config_set_key("max_segments", "101", false, NULL, err, sizeof(err)) != 0);
    assert(pico_coding_config_set_key("auto_continue", "yes", false, NULL, err, sizeof(err)) != 0);
    char* raw_after = read_text_file(cfg_path);
    assert(strcmp(raw, raw_after) == 0);
    free(raw);
    free(raw_after);

    pico_coding_config_t cfg;
    pico_coding_config_load(base, NULL, &cfg);
    assert(cfg.auto_continue == true);
    assert(cfg.max_segments == 7);
    assert(cfg.task_timeout_sec == 120);
    assert(cfg.task_token_budget == 32768);
    assert(fabs(cfg.task_cost_budget_usd - 0.5) < 1e-9);
}

static void
test_runtime_contracts_and_mapping(void)
{
    ai_runtime_limits_t def = ai_runtime_limits_default();
    assert(def.max_segments == 1);

    ai_runtime_context_t ctx;
    ai_runtime_context_init(&ctx);
    assert(ctx.stats.segments_used == 0);
    assert(ctx.stats.budget_reason[0] == '\0');
    assert(ctx.auto_continue == false);
    assert(ctx.limits_explicit == false);

    /* auto_continue = false */
    pico_coding_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_continue = false;
    cfg.max_segments = 5;
    cfg.task_timeout_sec = 60;
    cfg.task_token_budget = 10000;
    cfg.task_cost_budget_usd = 2.0;

    pico_coding_config_apply_runtime_limits(&ctx, 12, &cfg);
    assert(ctx.auto_continue == false);
    assert(ctx.limits_explicit == true);
    assert(ctx.limits.max_segments == 1);
    assert(ctx.limits.max_iterations == 12);
    assert(ctx.limits.timeout_ms == 60000);
    assert(ctx.limits.token_budget == 10000);
    assert(fabs(ctx.limits.cost_budget - 2.0) < 1e-9);
    assert(ctx.limits.tool_budget == 120);

    /* auto_continue = true, unset max_segments -> 10 */
    cfg.auto_continue = true;
    cfg.max_segments = 0;
    cfg.task_timeout_sec = 604800;
    pico_coding_config_apply_runtime_limits(&ctx, 20, &cfg);
    assert(ctx.auto_continue == true);
    assert(ctx.limits.max_segments == 10);
    assert(ctx.limits.timeout_ms == 604800000LL);
    assert(ctx.limits.tool_budget == 1200);

    /* Large valid values and overflow clamping */
    assert(pico_coding_effective_tool_budget(1000, true, 100) == 600000);
    assert(pico_coding_effective_tool_budget(INT_MAX / 2, true, 100) == INT_MAX);
    assert(pico_coding_task_timeout_ms(-5) == 0);
    assert(pico_coding_task_timeout_ms(0) == 0);

    /* NULL task_cfg forces disabled single-segment */
    pico_coding_config_apply_runtime_limits(&ctx, 15, NULL);
    assert(ctx.auto_continue == false);
    assert(ctx.limits.max_segments == 1);
    assert(ctx.limits.max_iterations == 15);
    assert(ctx.limits.timeout_ms == 0);
    assert(ctx.limits.token_budget == 0);
    assert(ctx.limits.cost_budget == 0.0);
    assert(ctx.limits_explicit == true);
    assert(pico_coding_effective_max_segments(NULL) == 1);

    /* Legacy sentinel survival */
    pico_task_limits_cfg_t tcfg = {
        .auto_continue = true,
        .max_segments = 3,
        .task_timeout_sec = -10,
        .task_token_budget = 32768,
        .task_cost_budget_usd = -1.0,
    };
    pico_coding_config_apply_task_limits(&ctx, 10, &tcfg);
    assert(ctx.limits_explicit == true);
    assert(ctx.limits.max_iterations == 10);
    assert(ctx.limits.token_budget == 32768);
    assert(ctx.limits.timeout_ms == 0);
    assert(ctx.limits.cost_budget == 0.0);

    /* check_pre_turn_ex: local vs cumulative iterations, cancel priority, byte-identical strings */
    ai_runtime_limits_t lim = {
        .max_iterations = 2,
        .timeout_ms = 5000,
        .token_budget = 1000,
        .tool_budget = 10,
        .cost_budget = 1.0,
    };
    ai_runtime_stats_t st;
    memset(&st, 0, sizeof(st));
    st.iterations_done = 5; /* above cap cumulatively */

    ai_runtime_status_t s_ex = {0};
    ai_runtime_status_t s_old = {0};
    ai_runtime_limit_stop_t stop = AI_RUNTIME_LIMIT_STOP_NONE;
    assert(ai_runtime_limits_check_pre_turn_ex(&lim, &st, 1, NULL, 100, &s_ex, &stop) == true);
    assert(stop == AI_RUNTIME_LIMIT_STOP_NONE);

    /* cancel beats everything */
    volatile bool cancel = true;
    assert(ai_runtime_limits_check_pre_turn_ex(&lim, &st, 99, &cancel, 999999, &s_ex, &stop) == false);
    assert(stop == AI_RUNTIME_LIMIT_STOP_CANCELLED);
    assert(ai_runtime_limits_check_pre_turn(&lim, &st, &cancel, 999999, &s_old) == false);
    assert(s_ex.code == s_old.code && strcmp(s_ex.message, s_old.message) == 0 &&
           strcmp(s_ex.detail, s_old.detail) == 0);

    /* max_iterations */
    assert(ai_runtime_limits_check_pre_turn_ex(&lim, &st, 2, NULL, 100, &s_ex, &stop) == false);
    assert(stop == AI_RUNTIME_LIMIT_STOP_MAX_ITERATIONS);
    assert(ai_runtime_limits_check_pre_turn(&lim, &st, NULL, 100, &s_old) == false);
    assert(s_ex.code == s_old.code && strcmp(s_ex.message, s_old.message) == 0 &&
           strcmp(s_ex.detail, s_old.detail) == 0);

    /* timeout */
    st.iterations_done = 0;
    assert(ai_runtime_limits_check_pre_turn_ex(&lim, &st, 0, NULL, 5000, &s_ex, &stop) == false);
    assert(stop == AI_RUNTIME_LIMIT_STOP_TIMEOUT);
    assert(ai_runtime_limits_check_pre_turn(&lim, &st, NULL, 5000, &s_old) == false);
    assert(s_ex.code == s_old.code && strcmp(s_ex.message, s_old.message) == 0 &&
           strcmp(s_ex.detail, s_old.detail) == 0);

    /* token_budget */
    st.total_tokens = 1000;
    assert(ai_runtime_limits_check_pre_turn_ex(&lim, &st, 0, NULL, 100, &s_ex, &stop) == false);
    assert(stop == AI_RUNTIME_LIMIT_STOP_TOKEN_BUDGET);
    assert(ai_runtime_limits_check_pre_turn(&lim, &st, NULL, 100, &s_old) == false);
    assert(s_ex.code == s_old.code && strcmp(s_ex.message, s_old.message) == 0 &&
           strcmp(s_ex.detail, s_old.detail) == 0);

    /* cost_budget */
    st.total_tokens = 0;
    st.total_cost = 1.0;
    assert(ai_runtime_limits_check_pre_turn_ex(&lim, &st, 0, NULL, 100, &s_ex, &stop) == false);
    assert(stop == AI_RUNTIME_LIMIT_STOP_COST_BUDGET);
    assert(ai_runtime_limits_check_pre_turn(&lim, &st, NULL, 100, &s_old) == false);
    assert(s_ex.code == s_old.code && strcmp(s_ex.message, s_old.message) == 0 &&
           strcmp(s_ex.detail, s_old.detail) == 0);

    ai_runtime_context_free(&ctx);
}

int
main(void)
{
    test_defaults_and_constants();
    test_layer_precedence();
    test_strict_validation();
    test_overrides();
    test_store_set_key_typed();
    test_runtime_contracts_and_mapping();
    printf("PASS test_auto_continue_config\n");
    return 0;
}
