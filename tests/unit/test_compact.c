#include "application/ai/config_provider.h"
#include "cli/session/coding_session.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/compact/coding_compact_priv.h"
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

    /* CJK UTF-8 & dense code/JSON token estimation + expanded model context windows */
    size_t zh_tok = coding_compact_estimate_text_tokens("你好世界，这是一个上下文压缩测试字符串");
    assert(zh_tok >= 20);
    size_t code_tok = coding_compact_estimate_text_tokens("{\"a\":[1,2,3],\"b\":{\"c\":\"d\"},\"e\":\"f\"}");
    size_t plain_tok = coding_compact_estimate_text_tokens("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    assert(code_tok > plain_tok);
    assert(coding_compact_model_context_window("claude-haiku-4-5") == 200000);
    assert(coding_compact_model_context_window("kimi-k2-0905") == 256000);
    assert(coding_compact_model_context_window("grok-4") == 256000);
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
    size_t bytes_before = 0;
    size_t bytes_after = 0;
    size_t pruned = coding_compact_micro_history(&hist, 2, 512, &saved, &bytes_before, &bytes_after);
    assert(pruned == 1);
    assert(saved > 1000);
    assert(bytes_before > bytes_after);
    const char* old_c = csilk_json_get_string(csilk_json_array_get(hist, 1), "content");
    const char* new_c = csilk_json_get_string(csilk_json_array_get(hist, 3), "content");
    assert(old_c && strstr(old_c, "[micro-compacted tool output:") != NULL);
    /* Deterministic stub: head preserved, no tail snippet (monotonic design). */
    assert(old_c && strstr(old_c, "Hello world_HEAD_") != NULL);
    assert(old_c && strstr(old_c, "_TAIL_END") == NULL);
    assert(new_c && strlen(new_c) == strlen(big));
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(hist, 1), "tool_call_id"), "tc_old") == 0);

    /* Monotonic re-run: a second pass over already-stubbed history is a noop
     * and leaves every byte identical (cache-stable prefix). */
    char* before_copy = strdup(old_c);
    pruned = coding_compact_micro_history(&hist, 2, 512, &saved, &bytes_before, &bytes_after);
    assert(pruned == 0);
    assert(bytes_before == bytes_after);
    const char* old_c2 = csilk_json_get_string(csilk_json_array_get(hist, 1), "content");
    assert(old_c2 && strcmp(old_c2, before_copy) == 0);
    free(before_copy);
    csilk_json_free(hist);

    /* AI messages array micro-compact. Layout mirrors a real wire history:
     * system -> user (sacred floor) -> assistant tool_calls -> old tool result
     * -> recent assistant -> recent tool result. The old tool (index 3) is
     * inside the prune window; the recent tool (index 5) is protected by
     * keep_recent_msgs=2. */
    csilk_ai_message_t msgs[6];
    memset(msgs, 0, sizeof(msgs));
    csilk_ai_tool_call_t etc_old = {
        .id = strdup("tc_old"),
        .name = strdup("read_file"),
        .arguments = strdup("{}"),
    };
    msgs[0] = (csilk_ai_message_t){.role = "system", .content = strdup("sys prompt")};
    msgs[1] = (csilk_ai_message_t){.role = "user", .content = strdup("u0")};
    msgs[2] = (csilk_ai_message_t){.role = "assistant", .tool_calls = &etc_old, .tool_call_count = 1};
    msgs[3] = (csilk_ai_message_t){.role = "tool", .content = strdup(big), .tool_call_id = strdup("tc_old")};
    msgs[4] = (csilk_ai_message_t){.role = "assistant", .content = strdup("a1")};
    msgs[5] = (csilk_ai_message_t){.role = "tool", .content = strdup(big), .tool_call_id = strdup("tc_new")};
    saved = 0;
    pruned = coding_compact_micro_ai_messages(msgs, 6, 2, 512, &saved, NULL, NULL);
    assert(pruned == 1);
    assert(saved > 1000);
    assert(strstr(msgs[3].content, "[micro-compacted tool output:") != NULL);
    assert(strstr(msgs[3].content, "Hello world_HEAD_") != NULL);
    /* Sacred floor: the system/user prefix is untouched. */
    assert(strcmp(msgs[0].content, "sys prompt") == 0);
    assert(strcmp(msgs[1].content, "u0") == 0);
    /* keep_recent_msgs=2 protects the newest tool result. */
    assert(strlen(msgs[5].content) == strlen(big));
    /* Monotonic re-run on the AI-message path is a byte-identical noop. */
    char* m3_copy = strdup(msgs[3].content);
    size_t re_pruned = coding_compact_micro_ai_messages(msgs, 6, 2, 512, &saved, NULL, NULL);
    assert(re_pruned == 0);
    assert(strcmp(msgs[3].content, m3_copy) == 0);
    free(m3_copy);
    free(etc_old.id);
    free(etc_old.name);
    free(etc_old.arguments);
    for (int i = 0; i < 6; i++) {
        free((void*)msgs[i].content);
        free((void*)msgs[i].tool_call_id);
    }

    /* Sacred floor: a tool result that sits BEFORE the first real user turn is
     * never rewritten, even when it is huge and inside the nominal window. */
    csilk_ai_message_t floor_msgs[3];
    memset(floor_msgs, 0, sizeof(floor_msgs));
    csilk_ai_tool_call_t etc_floor = {
        .id = strdup("tc_floor"),
        .name = strdup("read_file"),
        .arguments = strdup("{}"),
    };
    floor_msgs[0] = (csilk_ai_message_t){.role = "assistant", .tool_calls = &etc_floor, .tool_call_count = 1};
    floor_msgs[1] = (csilk_ai_message_t){.role = "tool", .content = strdup(big), .tool_call_id = strdup("tc_floor")};
    floor_msgs[2] = (csilk_ai_message_t){.role = "user", .content = strdup("first real prompt")};
    saved = 0;
    pruned = coding_compact_micro_ai_messages(floor_msgs, 3, 0, 512, &saved, NULL, NULL);
    assert(pruned == 0);
    assert(strlen(floor_msgs[1].content) == strlen(big));
    free(etc_floor.id);
    free(etc_floor.name);
    free(etc_floor.arguments);
    for (int i = 0; i < 3; i++) {
        free((void*)floor_msgs[i].content);
        free((void*)floor_msgs[i].tool_call_id);
    }

    /* Tool-aware JSON error stub + keep_recent_msgs=0 overflow recovery */
    char err_body[2048];
    memset(err_body, 'x', 1500);
    err_body[1500] = '\0';
    char json_err[2560];
    snprintf(json_err,
             sizeof(json_err),
             "{\"ok\":false,\"exit_code\":1,\"path\":\"src/app.c\",\"error\":\"undefined reference to foo\",\"stdout\":\"%s_ERR_TAIL_MARKER\"}",
             err_body);
    csilk_ai_message_t emsgs[2];
    memset(emsgs, 0, sizeof(emsgs));
    csilk_ai_tool_call_t etc = {
        .id = strdup("tc_err"),
        .name = strdup("shell_exec"),
        .arguments = strdup("{\"command\":\"make\"}"),
    };
    emsgs[0] = (csilk_ai_message_t){.role = "assistant", .tool_calls = &etc, .tool_call_count = 1};
    emsgs[1] = (csilk_ai_message_t){.role = "tool", .content = strdup(json_err), .tool_call_id = strdup("tc_err")};
    saved = 0;
    pruned = coding_compact_micro_ai_messages(emsgs, 2, 0, 512, &saved, NULL, NULL);
    assert(pruned == 1);
    assert(saved > 500);
    /* Deterministic stub keeps the tool name and the raw head of the output. */
    assert(strstr(emsgs[1].content, "shell_exec") != NULL);
    assert(strstr(emsgs[1].content, "{\"ok\":false") != NULL);
    /* The error body stays visible via the head, but the tail marker is gone. */
    assert(strstr(emsgs[1].content, "_ERR_TAIL_MARKER") == NULL);
    free(etc.id);
    free(etc.name);
    free(etc.arguments);
    free((void*)emsgs[1].content);
    free((void*)emsgs[1].tool_call_id);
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

static void
test_touched_files_and_rolling_heuristic(void)
{
    csilk_json_t* hist = csilk_json_array();
    csilk_json_array_append(hist, make_msg("system", "sys"));

    /* Prior summary (> 200 bytes) followed by synthetic bridge */
    char prior_sum[512];
    snprintf(prior_sum,
             sizeof(prior_sum),
             "[Compacted conversation summary (LLM)]\n## Key Decisions & Constraints\n"
             "UNIQUE_PRIOR_FACT_KEEP_FULL_BODY_0123456789_ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789_ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789_ABCDEFGHIJKLMNOPQRSTUVWXYZ");
    csilk_json_t* ps = make_msg("user", prior_sum);
    csilk_json_add_object(ps, "pico_compact", csilk_json_object());
    csilk_json_array_append(hist, ps);
    csilk_json_array_append(
        hist,
        make_msg("assistant",
                 "Acknowledged. I have the compacted context and will continue from here."));

    /* 32 earlier read_file calls that should NOT crowd out later modified files */
    for (int i = 0; i < 32; i++) {
        csilk_json_t* asst = make_msg("assistant", "");
        csilk_json_t* tcs = csilk_json_array();
        csilk_json_t* tc = csilk_json_object();
        char          id[32], args[128];
        snprintf(id, sizeof(id), "rf_%d", i);
        snprintf(args, sizeof(args), "{\"path\":\"src/read_only_%02d.c\"}", i);
        csilk_json_add_string(tc, "id", id);
        csilk_json_add_string(tc, "name", "read_file");
        csilk_json_add_string(tc, "arguments", args);
        csilk_json_array_append(tcs, tc);
        csilk_json_add_array(asst, "tool_calls", tcs);
        csilk_json_array_append(hist, asst);
        csilk_json_t* tr = make_msg("tool", "read ok");
        csilk_json_add_string(tr, "tool_call_id", id);
        csilk_json_array_append(hist, tr);
    }

    /* Modified file via apply_patch with Move to and unified diff +++ b/ */
    csilk_json_t* patch_asst = make_msg("assistant", "");
    csilk_json_t* ptcs = csilk_json_array();
    csilk_json_t* ptc = csilk_json_object();
    csilk_json_add_string(ptc, "id", "p_mod");
    csilk_json_add_string(ptc, "name", "apply_patch");
    csilk_json_add_string(
        ptc,
        "arguments",
        "{\"patch\":\"*** Update File: src/old_name.c\\n*** Move to: src/new_name.c\\n+++ b/src/unified.c\\n\"}");
    csilk_json_array_append(ptcs, ptc);
    csilk_json_add_array(patch_asst, "tool_calls", ptcs);
    csilk_json_array_append(hist, patch_asst);
    csilk_json_t* ptr = make_msg("tool", "{\"ok\":false,\"error\":\"patch conflict marker\"}");
    csilk_json_add_string(ptr, "tool_call_id", "p_mod");
    csilk_json_array_append(hist, ptr);

    /* Add 30 more messages to trigger recency windowing inside heuristic digest */
    for (int i = 0; i < 30; i++) {
        char buf[96];
        snprintf(buf, sizeof(buf), "msg_seq_%02d_MARKER", i);
        csilk_json_array_append(hist, make_msg((i % 2 == 0) ? "user" : "assistant", buf));
    }

    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.allow_llm = false;
    opts.run_hooks = false;
    opts.keep_min_messages = 4;

    coding_compact_result_t res;
    assert(coding_compact_history(&hist, &opts, &res) == 0);
    assert(res.compacted);
    assert(strstr(res.summary, "UNIQUE_PRIOR_FACT_KEEP_FULL_BODY") != NULL);
    assert(strstr(res.summary, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != NULL);
    assert(strstr(res.summary, "### Prior Summary") != NULL);
    assert(strstr(res.summary, "src/new_name.c (modified)") != NULL);
    assert(strstr(res.summary, "src/unified.c (modified)") != NULL);
    assert(strstr(res.summary, "### Recent Errors / Key Signals") != NULL);
    assert(strstr(res.summary, "patch conflict marker") != NULL);
    assert(strstr(res.summary, "msg_seq_25_MARKER") != NULL);
    assert(strstr(res.summary, "Acknowledged. I have the compacted context") == NULL);

    coding_compact_result_free(&res);
    csilk_json_free(hist);
}

static void
test_cancel_manual_small_and_history_export(void)
{
    /* Cancel token aborts compaction without mutating history */
    csilk_json_t* chist = csilk_json_array();
    for (int i = 0; i < 8; i++) {
        csilk_json_array_append(chist, make_msg((i % 2 == 0) ? "user" : "assistant", "cancel_msg"));
    }
    volatile bool cancelled = true;
    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.allow_llm = false;
    copts.run_hooks = false;
    copts.cancel_token = &cancelled;
    coding_compact_result_t cres;
    assert(coding_compact_history(&chist, &copts, &cres) == 0);
    assert(!cres.compacted);
    assert(csilk_json_array_size(chist) == 8);
    coding_compact_result_free(&cres);
    csilk_json_free(chist);

    /* Manual /compact on 3 non-sys messages compacts down to 2 tail messages */
    csilk_json_t* shist = csilk_json_array();
    csilk_json_array_append(shist, make_msg("user", "first"));
    csilk_json_array_append(shist, make_msg("assistant", "second"));
    csilk_json_array_append(shist, make_msg("user", "third"));
    copts.cancel_token = NULL;
    copts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
    copts.keep_min_messages = 4;
    assert(coding_compact_history(&shist, &copts, &cres) == 0);
    assert(cres.compacted);
    assert(cres.messages_compacted == 1);
    coding_compact_result_free(&cres);
    csilk_json_free(shist);

    /* Export session history from live AI messages after mid-turn compaction */
    csilk_ai_tool_call_t tc = {.id = "c1", .name = "read_file", .arguments = "{}"};
    csilk_ai_message_t   amsgs[8];
    memset(amsgs, 0, sizeof(amsgs));
    amsgs[0] = (csilk_ai_message_t){.role = "system", .content = "system prompt"};
    amsgs[1] = (csilk_ai_message_t){.role = "user", .content = "[Compacted conversation summary (heuristic)]\n## Summary\nkept"};
    amsgs[2] = (csilk_ai_message_t){.role = "assistant", .content = "Acknowledged. I have the compacted context and will continue from here."};
    amsgs[3] = (csilk_ai_message_t){.role = "user", .content = "[Runtime notice] stop repeating"};
    amsgs[4] = (csilk_ai_message_t){.role = "user", .content = "real user follow-up"};
    amsgs[5] = (csilk_ai_message_t){.role = "assistant", .content = "calling tool", .tool_calls = &tc, .tool_call_count = 1};
    amsgs[6] = (csilk_ai_message_t){.role = "tool", .content = "tool body", .tool_call_id = "c1"};
    amsgs[7] = (csilk_ai_message_t){.role = "assistant", .content = "plain assistant reply"};

    csilk_json_t* exported = coding_compact_export_history_from_ai_messages(
        amsgs, 8, "mid_turn", "heuristic", 10, 5000, 1200, NULL);
    assert(exported != NULL);
    /* summary(user) -> bridge(assistant) -> real user -> plain assistant */
    assert(csilk_json_array_size(exported) == 4);
    assert(csilk_json_get_object(csilk_json_array_get(exported, 0), "pico_compact") != NULL);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(exported, 0), "role"), "user") == 0);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(exported, 1), "role"), "assistant") == 0);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(exported, 2), "content"), "real user follow-up") == 0);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(exported, 3), "content"), "plain assistant reply") == 0);
    csilk_json_free(exported);
}

/* -------------------------------------------------------------------------- */
/* Async pre-compaction state machine                                         */
/* -------------------------------------------------------------------------- */

static void
test_precompute_state_machine(void)
{
    /* Feature flag defaults to on; env override disables it. */
    assert(coding_compact_precompute_enabled());
    setenv("PICO_AGENT_COMPACT_PRECOMPUTE", "0", 1);
    assert(!coding_compact_precompute_enabled());
    unsetenv("PICO_AGENT_COMPACT_PRECOMPUTE");
    assert(coding_compact_precompute_enabled());

    /* Breaker starts closed. */
    assert(!coding_compact_precompute_breaker_open());
    coding_compact_precompute_note_success();
    assert(!coding_compact_precompute_breaker_open());

    /* Kick with no messages / degenerate window is refused. */
    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.allow_llm = true;
    assert(!coding_compact_precompute_kick(NULL, 0, 0, 0, &copts, "s"));

    csilk_ai_message_t msgs[2] = {0};
    msgs[0] = (csilk_ai_message_t){.role = "system", .content = "sys"};
    msgs[1] = (csilk_ai_message_t){.role = "user", .content = "hello"};
    /* summarize_end <= sys_end: nothing to summarize. */
    assert(!coding_compact_precompute_kick(msgs, 2, 1, 1, &copts, "s"));

    /* Cancel with nothing in flight is a safe no-op. */
    coding_compact_precompute_cancel();

    /* Harvest with nothing ready returns false. */
    char* summary = NULL;
    size_t tokens = 0;
    assert(!coding_compact_precompute_harvest(&summary, &tokens));
    assert(summary == NULL);
}

static void
test_precomputed_apply_net_loss_guard(void)
{
    /* The precomputed-apply seam must reject a summary that is not smaller
     * than the window it replaces (net-loss guard), falling back to the
     * heuristic instead of growing the history. */
    csilk_ai_message_t msgs[6];
    memset(msgs, 0, sizeof(msgs));
    char* big = (char*)malloc(4096);
    assert(big != NULL);
    memset(big, 'x', 4095);
    big[4095] = '\0';

    msgs[0] = (csilk_ai_message_t){.role = "system", .content = strdup("sys")};
    msgs[1] = (csilk_ai_message_t){.role = "user", .content = strdup("task")};
    msgs[2] = (csilk_ai_message_t){.role = "assistant", .content = strdup(big)};
    msgs[3] = (csilk_ai_message_t){.role = "tool", .content = strdup(big), .tool_call_id = strdup("t1")};
    msgs[4] = (csilk_ai_message_t){.role = "assistant", .content = strdup("done")};
    msgs[5] = (csilk_ai_message_t){.role = "user", .content = strdup("next")};

    coding_compact_options_t copts;
    coding_compact_options_init(&copts);
    copts.trigger = CODING_COMPACT_TRIGGER_MID_TURN;
    copts.allow_llm = false; /* force deterministic path */
    copts.run_hooks = false;
    copts.keep_min_messages = 1;

    /* A huge "precomputed" summary must NOT be applied verbatim. Use varied
     * content so the token estimator does not under-count a repetitive fill
     * (the guard compares estimated tokens, not bytes). */
    size_t hcap = 64 * 1024;
    char* huge_summary = (char*)malloc(hcap);
    assert(huge_summary != NULL);
    for (size_t i = 0; i + 64 < hcap; i += 64) {
        snprintf(huge_summary + i, 64, "segment %zu filler words to inflate token estimate\n", i);
    }
    huge_summary[hcap - 1] = '\0';

    size_t mc = 6;
    csilk_ai_message_t* msgs_heap = msgs;
    coding_compact_result_t cres;
    int rc = coding_compact_ai_messages_precomputed(&msgs_heap, &mc, &copts, huge_summary, &cres);
    assert(rc == 0);
    if (cres.compacted) {
        /* If it compacted, history must not have grown and tokens must not
         * increase (net-loss guard rejects the oversized summary). */
        assert(cres.messages_after <= 6);
        assert(cres.tokens_after <= cres.tokens_before);
    }
    coding_compact_result_free(&cres);
    free(huge_summary);
    for (size_t i = 0; i < mc; i++) {
        coding_compact_free_ai_message_contents(&msgs_heap[i]);
    }
    free(big);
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
    test_touched_files_and_rolling_heuristic();
    printf("[OK] two-pass touched files & rolling recency-biased heuristic\n");
    test_cancel_manual_small_and_history_export();
    printf("[OK] cancellation, small manual compact & live history export\n");
    test_precompute_state_machine();
    printf("[OK] precompute state machine (flag/breaker/kick/harvest/cancel)\n");
    test_precomputed_apply_net_loss_guard();
    printf("[OK] precomputed apply net-loss guard\n");
    printf("ALL COMPACT TESTS PASSED\n");
    return 0;
}
