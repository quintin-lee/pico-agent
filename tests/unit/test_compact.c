#include "application/ai/config_provider.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/runtime/context.h"
#include "services/ai/runtime/loop_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_text_file(const char* path, const char* content)
{
    FILE* f = fopen(path, "wb");
    assert(f != NULL);
    fwrite(content, 1, strlen(content), f);
    fclose(f);
}

static char*
read_text_file(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static csilk_json_t*
make_msg(const char* role, const char* content)
{
    csilk_json_t* m = csilk_json_object();
    csilk_json_add_string(m, "role", role);
    csilk_json_add_string(m, "content", content);
    return m;
}

static void
test_token_estimation_and_resolution(void)
{
    assert(coding_compact_estimate_text_tokens("") == 0);
    size_t ascii_tok = coding_compact_estimate_text_tokens("hello world this is a test string 1234567890");
    assert(ascii_tok > 8 && ascii_tok < 20);
    size_t cjk_tok = coding_compact_estimate_text_tokens("Hello world this is a context compaction test");
    assert(cjk_tok >= 10);

    csilk_json_t* m = make_msg("assistant", "");
    csilk_json_t* tcs = csilk_json_array();
    csilk_json_t* tc = csilk_json_object();
    csilk_json_add_string(tc, "id", "call_1");
    csilk_json_add_string(tc, "name", "read_file");
    csilk_json_add_string(tc, "arguments", "{\"path\":\"src/main.c\",\"start\":1,\"end\":100}");
    csilk_json_array_append(tcs, tc);
    csilk_json_add_array(m, "tool_calls", tcs);
    size_t mt = coding_compact_estimate_json_msg_tokens(m);
    assert(mt > 15);
    csilk_json_free(m);

    assert(coding_compact_effective_context_tokens(100, 500) == 500);
    assert(coding_compact_effective_context_tokens(600, 500) == 600);
    assert(coding_compact_adjust_prompt_tokens(1000, 800, 300) == 500);
    assert(coding_compact_adjust_prompt_tokens(0, 800, 300) == 0);

    unsetenv("PICO_AGENT_CTX_WINDOW");
    assert(coding_compact_resolve_context_window(0) == 128000);
    assert(coding_compact_resolve_context_window(64000) == 64000);
    setenv("PICO_AGENT_CTX_WINDOW", "32000", 1);
    assert(coding_compact_resolve_context_window(64000) == 32000);
    unsetenv("PICO_AGENT_CTX_WINDOW");

    assert(coding_compact_resolve_threshold_pct(0) == 80);
    assert(coding_compact_resolve_threshold_pct(-1) == -1);
    assert(coding_compact_resolve_threshold_pct(20) == 40);
    assert(coding_compact_resolve_threshold_pct(99) == 95);
    assert(coding_compact_resolve_threshold_pct(70) == 70);
}

static void
test_micro_compact(void)
{
    char big[2048];
    memset(big, 'A', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    memcpy(big, "Hello world_HEAD_", strlen("Hello world_HEAD_"));
    memcpy(big + sizeof(big) - 10, "_TAIL_END", 9);

    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, make_msg("user", "u0"));
    csilk_json_t* old_tool = make_msg("tool", big);
    csilk_json_add_string(old_tool, "tool_call_id", "tc_old");
    csilk_json_array_append(hist, old_tool);
    csilk_json_array_append(hist, make_msg("assistant", "a1"));
    csilk_json_t* new_tool = make_msg("tool", big);
    csilk_json_add_string(new_tool, "tool_call_id", "tc_new");
    csilk_json_array_append(hist, new_tool);

    size_t saved = 0;
    size_t pruned = coding_compact_micro_history(&hist, 2, 512, &saved);
    assert(pruned == 1);
    assert(saved > 1000);
    const char* old_c = csilk_json_get_string(csilk_json_array_get(hist, 1), "content");
    const char* new_c = csilk_json_get_string(csilk_json_array_get(hist, 3), "content");
    assert(old_c && strstr(old_c, "[micro-compacted tool output:") != NULL);
    assert(old_c && strstr(old_c, "_TAIL_END") != NULL);
    assert(new_c && strlen(new_c) == strlen(big));
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(hist, 1), "tool_call_id"), "tc_old") == 0);
    csilk_json_free(hist);

    /* AI messages array micro-compact */
    csilk_ai_message_t msgs[4];
    memset(msgs, 0, sizeof(msgs));
    msgs[0] = (csilk_ai_message_t){.role = "user", .content = strdup("u0")};
    msgs[1] = (csilk_ai_message_t){.role = "tool", .content = strdup(big), .tool_call_id = strdup("tc_old")};
    msgs[2] = (csilk_ai_message_t){.role = "assistant", .content = strdup("a1")};
    msgs[3] = (csilk_ai_message_t){.role = "tool", .content = strdup(big), .tool_call_id = strdup("tc_new")};
    saved = 0;
    pruned = coding_compact_micro_ai_messages(msgs, 4, 2, 512, &saved);
    assert(pruned == 1);
    assert(saved > 1000);
    assert(strstr(msgs[1].content, "[micro-compacted tool output:") != NULL);
    assert(strlen(msgs[3].content) == strlen(big));
    for (int i = 0; i < 4; i++) {
        free((void*)msgs[i].content);
        free((void*)msgs[i].tool_call_id);
    }
}

static void
test_split_tool_pair_protection(void)
{
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, make_msg("system", "sys prompt"));
    csilk_json_array_append(hist, make_msg("user", "goal 1"));

    csilk_json_t* asst_tc = make_msg("assistant", "");
    csilk_json_t* tcs = csilk_json_array();
    csilk_json_t* tc = csilk_json_object();
    csilk_json_add_string(tc, "id", "c1");
    csilk_json_add_string(tc, "name", "apply_patch");
    csilk_json_add_string(tc, "arguments", "{\"patch\":\"*** Update File: src/foo.c\\n@@\\n\"}");
    csilk_json_array_append(tcs, tc);
    csilk_json_add_array(asst_tc, "tool_calls", tcs);
    csilk_json_array_append(hist, asst_tc);

    csilk_json_t* tool_r = make_msg("tool", "patched ok");
    csilk_json_add_string(tool_r, "tool_call_id", "c1");
    csilk_json_array_append(hist, tool_r);

    /* Add 4 tail messages so split lands right around index 3 (inside tool group) */
    csilk_json_array_append(hist, make_msg("user", "u2"));
    csilk_json_array_append(hist, make_msg("assistant", "a2"));
    csilk_json_array_append(hist, make_msg("user", "u3"));
    csilk_json_array_append(hist, make_msg("assistant", "a3"));

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    opts.focus = "keep patch";
    opts.active_plan_json = "{\"plan\":[{\"step\":\"Add unit test\",\"status\":\"in_progress\"}]}";
    opts.allow_llm = false;
    opts.run_hooks = false;
    opts.keep_min_messages = 5;

    coding_compact_result_t res;
    assert(coding_compact_history(&hist, &opts, &res) == 0);
    assert(res.compacted);
    assert(res.strategy == CODING_COMPACT_STRATEGY_HEURISTIC);
    /* Ensure system message preserved at index 0 */
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(hist, 0), "role"), "system") == 0);
    /* Ensure summary at index 1 has pico_compact metadata, focus, plan, and touched file */
    csilk_json_t* sm = csilk_json_array_get(hist, 1);
    assert(csilk_json_get_object(sm, "pico_compact") != NULL);
    const char* scont = csilk_json_get_string(sm, "content");
    assert(strstr(scont, "focus: keep patch") != NULL);
    assert(strstr(scont, "Add unit test") != NULL);
    assert(strstr(scont, "src/foo.c") != NULL);

    /* Verify NO orphan tool message follows the summary without its parent assistant */
    if (csilk_json_array_size(hist) > 2) {
        const char* next_role = csilk_json_get_string(csilk_json_array_get(hist, 2), "role");
        assert(strcmp(next_role, "tool") != 0);
    }
    coding_compact_result_free(&res);
    csilk_json_free(hist);
}

static void
test_hooks_and_session_roundtrip(void)
{
    char tmpdir[] = "/tmp/pico-compact-test-XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);

    char post_log[256];
    snprintf(post_log, sizeof(post_log), "%s/post.json", tmpdir);

    /* PreCompact exit 2 blocks compaction without mutating history */
    ai_coding_hooks_t hk;
    memset(&hk, 0, sizeof(hk));
    snprintf(hk.pre_compact[0], sizeof(hk.pre_compact[0]), "echo 'hold compaction' >&2; exit 2");
    hk.pre_compact_count = 1;
    coding_hooks_set(&hk);
    coding_hooks_set_enabled(true);

    csilk_json_t* hist = csilk_json_array();
    for (int i = 0; i < 8; i++) {
        char msg[32];
        snprintf(msg, sizeof(msg), "turn_%d", i);
        csilk_json_array_append(hist, make_msg((i % 2 == 0) ? "user" : "assistant", msg));
    }

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.workspace_root = tmpdir;
    opts.session_id = "sess-hook-test";
    opts.focus = "security";
    opts.allow_llm = false;
    opts.run_hooks = true;

    coding_compact_result_t res;
    assert(coding_compact_history(&hist, &opts, &res) == 0);
    assert(!res.compacted);
    assert(res.blocked_by_hook);
    assert(strstr(res.block_reason, "hold compaction") != NULL);
    assert(csilk_json_array_size(hist) == 8);
    coding_compact_result_free(&res);

    /* Allow PreCompact and verify PostCompact receives JSON payload */
    memset(&hk, 0, sizeof(hk));
    snprintf(hk.post_compact[0], sizeof(hk.post_compact[0]), "cat > '%s'", post_log);
    hk.post_compact_count = 1;
    coding_hooks_set(&hk);

    assert(coding_compact_history(&hist, &opts, &res) == 0);
    assert(res.compacted);
    assert(!res.blocked_by_hook);
    coding_compact_result_free(&res);

    char* pload = read_text_file(post_log);
    assert(pload != NULL);
    assert(strstr(pload, "\"event\":\"PostCompact\"") != NULL);
    assert(strstr(pload, "\"session_id\":\"sess-hook-test\"") != NULL);
    assert(strstr(pload, "\"strategy\":\"heuristic\"") != NULL);
    free(pload);
    coding_hooks_clear();

    /* Session save/load preserves pico_compact, compact_count, last_prompt_tokens, and title skips summary */
    char home_override[512];
    snprintf(home_override, sizeof(home_override), "%s/home", tmpdir);
    mkdir(home_override, 0700);
    const char* old_home = getenv("HOME");
    char*       old_home_copy = old_home ? strdup(old_home) : NULL;
    setenv("HOME", home_override, 1);

    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    pico_cli_session_generate_id(meta.id, sizeof(meta.id));
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", tmpdir);
    meta.compact_count = 3;
    meta.last_prompt_tokens = 4200;
    assert(pico_cli_session_save(&meta, hist) == 0);

    pico_cli_session_meta_t loaded;
    csilk_json_t*           lhist = NULL;
    assert(pico_cli_session_load(meta.id, &loaded, &lhist) == 0);
    assert(loaded.compact_count == 3);
    assert(loaded.last_prompt_tokens == 4200);
    assert(strcmp(loaded.title, "turn_4") == 0); /* skipped compact summary at index 0 */
    assert(csilk_json_get_object(csilk_json_array_get(lhist, 0), "pico_compact") != NULL);
    csilk_json_free(lhist);
    csilk_json_free(hist);

    if (old_home_copy) {
        setenv("HOME", old_home_copy, 1);
        free(old_home_copy);
    } else {
        unsetenv("HOME");
    }
    unlink(post_log);
    rmdir(home_override);
    rmdir(tmpdir);
}

static void
test_loop_env_ownership_and_ai_compact(void)
{
    char tmpdir[] = "/tmp/pico-compact-env-XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);

    char cfg_path[512];
    snprintf(cfg_path, sizeof(cfg_path), "%s/ai.json", tmpdir);
    const char* test_cfg =
        "{\"default_provider\":\"ollama\",\"default_model\":\"qwen\",\"system_prompt\":\"SYS_OWN_TEST\","
        "\"providers\":[{\"id\":\"ollama\",\"name\":\"Ollama\",\"driver\":\"ollama\","
        "\"base_url\":\"http://127.0.0.1:11434/v1\",\"models\":[\"qwen\"]}]}";
    write_text_file(cfg_path, test_cfg);
    setenv("AI_CONFIG", cfg_path, 1);
    ai_config_provider_init(NULL);

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.enable_coding_tools = true;
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", tmpdir);
    csilk_json_t* msgs = csilk_json_array();
    for (int i = 0; i < 10; i++) {
        char buf[64];
        snprintf(buf, sizeof(buf), "env_msg_%d", i);
        csilk_json_array_append(msgs, make_msg((i % 2 == 0) ? "user" : "assistant", buf));
    }
    csilk_json_free(rctx.messages);
    rctx.messages = msgs;

    loop_exec_env_t     env;
    ai_runtime_status_t st = loop_prepare_env(&rctx, NULL, NULL, &env);
    assert(st.code == AI_RUNTIME_ERR_OK);
    assert(env.mc == 11); /* 1 system + 10 msgs */

    /* Compact live env.msgs (including messages < initial_mc!) */
    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.trigger = CODING_COMPACT_TRIGGER_MID_TURN;
    copts.allow_llm = false;
    copts.run_hooks = false;
    copts.keep_min_messages = 4;

    coding_compact_result_t cres;
    assert(coding_compact_ai_messages(&env.msgs, &env.mc, &copts, &cres) == 0);
    assert(cres.compacted);
    assert(env.mc == 7); /* 1 system + 1 summary (user) + 1 bridge (assistant) + 4 tail */
    assert(strcmp(env.msgs[0].role, "system") == 0);
    assert(strstr(env.msgs[0].content, "SYS_OWN_TEST") != NULL);
    assert(strstr(env.msgs[1].content, "[Compacted conversation summary") != NULL);
    assert(strcmp(env.msgs[2].role, "assistant") == 0);
    assert(strcmp(env.msgs[3].role, "user") == 0);
    coding_compact_result_free(&cres);

    if (env.auto_created_trace && env.trace) {
        ai_trace_destroy(env.trace);
    }
    loop_cleanup_env(&env);
    ai_runtime_context_free(&rctx);
    ai_config_provider_shutdown();
    unlink(cfg_path);
    rmdir(tmpdir);
}

int
main(void)
{
    test_token_estimation_and_resolution();
    printf("[OK] token estimation & resolution\n");
    test_micro_compact();
    printf("[OK] micro-compact (JSON + AI messages)\n");
    test_split_tool_pair_protection();
    printf("[OK] split-point & tool_call pair protection\n");
    test_hooks_and_session_roundtrip();
    printf("[OK] PreCompact/PostCompact hooks & session roundtrip\n");
    test_loop_env_ownership_and_ai_compact();
    printf("[OK] loop_prepare_env ownership & live AI message compaction\n");
    printf("ALL COMPACT TESTS PASSED\n");
    return 0;
}
