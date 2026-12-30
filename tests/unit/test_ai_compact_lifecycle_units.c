/**
 * @file test_ai_compact_lifecycle_units.c
 * @brief Unit tests for precompute sidecar lifecycle, active-read exemption and
 *        giant-turn split policy.
 */
#include "csilk/csilk.h"
#include "services/ai/coding/compact/coding_compact.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char*
read_text(const char* path)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, fp);
    buf[n] = '\0';
    fclose(fp);
    return buf;
}

static void
write_text(const char* path, const char* text)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    fputs(text, fp);
    fclose(fp);
}

static char*
big_text(size_t len, char ch)
{
    char* s = (char*)malloc(len + 1);
    assert(s != NULL);
    memset(s, ch, len);
    s[len] = '\0';
    return s;
}

static void
test_semantic_fingerprint(void)
{
    csilk_ai_tool_call_t tc = {.id = "c1", .name = "read_file", .arguments = "{\"path\":\"a.c\"}"};
    csilk_ai_message_t   msgs[5];
    memset(msgs, 0, sizeof(msgs));
    msgs[0] = (csilk_ai_message_t){.role = "system", .content = "sys"};
    msgs[1] = (csilk_ai_message_t){.role = "user", .content = "task"};
    msgs[2] = (csilk_ai_message_t){
        .role = "assistant", .content = "reading", .tool_calls = &tc, .tool_call_count = 1};
    csilk_ai_tool_call_t tc2 = tc;
    msgs[2].tool_calls = &tc2;
    msgs[3] = (csilk_ai_message_t){.role = "tool", .content = "BIG OUTPUT ONE", .tool_call_id = "c1"};
    msgs[4] = (csilk_ai_message_t){.role = "assistant", .content = "done"};

    char* fp1 = coding_compact_semantic_fingerprint_ai(msgs, 5, 4);
    assert(fp1 != NULL && strlen(fp1) == 64);
    char* fp2 = coding_compact_semantic_fingerprint_ai(msgs, 5, 4);
    assert(fp2 != NULL && strcmp(fp1, fp2) == 0);
    free(fp2);

    /* Tool output bodies are deliberately excluded (benign micro-folding). */
    msgs[3].content = "BIG OUTPUT TWO COMPLETELY DIFFERENT";
    char* fp3 = coding_compact_semantic_fingerprint_ai(msgs, 5, 4);
    assert(fp3 != NULL && strcmp(fp1, fp3) == 0);
    free(fp3);

    /* Non-tool text changes invalidate. */
    msgs[2].content = "reading changed";
    char* fp4 = coding_compact_semantic_fingerprint_ai(msgs, 5, 4);
    assert(fp4 != NULL && strcmp(fp1, fp4) != 0);
    free(fp4);
    msgs[2].content = "reading";

    /* Tool-call arguments changes invalidate. */
    tc2.arguments = "{\"path\":\"b.c\"}";
    msgs[2].tool_calls = &tc2;
    char* fp5 = coding_compact_semantic_fingerprint_ai(msgs, 5, 4);
    assert(fp5 != NULL && strcmp(fp1, fp5) != 0);
    free(fp5);

    /* summarized_end clamps to mc and prefixes differ. */
    char* fp_pre = coding_compact_semantic_fingerprint_ai(msgs, 5, 2);
    assert(fp_pre != NULL && strcmp(fp1, fp_pre) != 0);
    free(fp_pre);

    free(fp1);
    printf("[PASS] semantic fingerprint skips tool bodies, tracks edits\n");
}

static void
test_sidecar_roundtrip_and_corruption(void)
{
    char tmpl[] = "/tmp/pico-precompact-XXXXXX";
    char* home = mkdtemp(tmpl);
    assert(home != NULL);
    setenv("PICO_AGENT_HOME", home, 1);

    char* path = coding_compact_precompute_sidecar_path("sess/../weird id");
    assert(path != NULL);
    assert(strstr(path, "/precompact/") != NULL);
    assert(strstr(path, "..") == NULL);
    assert(strstr(path, "weird") != NULL);

    coding_compact_sidecar_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.schema_version = 1;
    sc.summarized_end = 4;
    sc.drain_to = 4;
    sc.semantic_fingerprint = strdup("abcdef");
    sc.summary = strdup("summary text");
    sc.created_ms = 123456789ULL;
    sc.giant_turn_split = true;
    assert(coding_compact_precompute_sidecar_save(path, &sc));

    coding_compact_sidecar_t loaded;
    memset(&loaded, 0, sizeof(loaded));
    assert(coding_compact_precompute_sidecar_load(path, &loaded));
    assert(loaded.schema_version == 1 && loaded.summarized_end == 4 && loaded.drain_to == 4);
    assert(loaded.semantic_fingerprint && strcmp(loaded.semantic_fingerprint, "abcdef") == 0);
    assert(loaded.summary && strcmp(loaded.summary, "summary text") == 0);
    assert(loaded.created_ms == 123456789ULL && loaded.giant_turn_split);
    coding_compact_sidecar_free(&loaded);

    /* Corrupt JSON is tolerant: removed, returns false. */
    write_text(path, "{not json");
    memset(&loaded, 0, sizeof(loaded));
    assert(!coding_compact_precompute_sidecar_load(path, &loaded));
    assert(access(path, F_OK) != 0);

    /* Unsupported schema version is likewise removed. */
    assert(coding_compact_precompute_sidecar_save(path, &sc));
    char* raw = read_text(path);
    assert(raw != NULL);
    char* vpos = strstr(raw, "\"schema_version\":");
    assert(vpos != NULL);
    /* Replace the schema version digits with 99. */
    char* digits = vpos + strlen("\"schema_version\":");
    while (*digits == ' ') {
        digits++;
    }
    digits[0] = '9';
    digits[1] = '9';
    write_text(path, raw);
    free(raw);
    memset(&loaded, 0, sizeof(loaded));
    assert(!coding_compact_precompute_sidecar_load(path, &loaded));
    assert(access(path, F_OK) != 0);

    coding_compact_sidecar_free(&sc);
    free(path);
    unsetenv("PICO_AGENT_HOME");
    printf("[PASS] sidecar atomic roundtrip and tolerant corrupt/version cleanup\n");
}

static void
test_sidecar_validation_and_purge(void)
{
    char tmpl[] = "/tmp/pico-precompact-session-XXXXXX";
    char* home = mkdtemp(tmpl);
    assert(home != NULL);
    setenv("PICO_AGENT_HOME", home, 1);

    csilk_ai_message_t msgs[6];
    memset(msgs, 0, sizeof(msgs));
    char* big = big_text(3000, 'x');
    msgs[0] = (csilk_ai_message_t){.role = "system", .content = "sys"};
    msgs[1] = (csilk_ai_message_t){.role = "user", .content = "task"};
    msgs[2] = (csilk_ai_message_t){.role = "assistant", .content = big};
    msgs[3] = (csilk_ai_message_t){.role = "tool", .content = big, .tool_call_id = "t1"};
    msgs[4] = (csilk_ai_message_t){.role = "assistant", .content = "answer"};
    msgs[5] = (csilk_ai_message_t){.role = "user", .content = "next"};

    char* path = coding_compact_precompute_sidecar_path("sess-valid");
    coding_compact_sidecar_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.schema_version = 1;
    sc.summarized_end = 4;
    sc.drain_to = 4;
    sc.semantic_fingerprint = coding_compact_semantic_fingerprint_ai(msgs, 6, 4);
    sc.summary = strdup("persisted summary");
    sc.created_ms = 42;
    sc.giant_turn_split = false;
    assert(coding_compact_precompute_sidecar_save(path, &sc));

    char* summary = NULL;
    size_t tokens = 0;
    assert(coding_compact_precompute_harvest_session("sess-valid", msgs, 6, &summary, &tokens));
    assert(summary && strcmp(summary, "persisted summary") == 0 && tokens > 0);
    free(summary);
    /* Valid sidecar is consumed and removed. */
    assert(access(path, F_OK) != 0);

    /* Stale fingerprint: harvest rejects and removes the sidecar. */
    assert(coding_compact_precompute_sidecar_save(path, &sc));
    msgs[1].content = "task edited";
    summary = NULL;
    tokens = 0;
    assert(!coding_compact_precompute_harvest_session("sess-valid", msgs, 6, &summary, &tokens));
    assert(summary == NULL && access(path, F_OK) != 0);
    msgs[1].content = "task";

    /* Out-of-bounds sidecar is rejected and removed. */
    coding_compact_sidecar_t bad = sc;
    bad.summarized_end = 99;
    bad.drain_to = 4;
    bad.semantic_fingerprint = strdup(sc.semantic_fingerprint);
    bad.summary = strdup("bad bounds");
    assert(coding_compact_precompute_sidecar_save(path, &bad));
    summary = NULL;
    assert(!coding_compact_precompute_harvest_session("sess-valid", msgs, 6, &summary, &tokens));
    assert(access(path, F_OK) != 0);
    coding_compact_sidecar_free(&bad);

    /* Explicit invalidate/purge removes persisted sidecars. */
    assert(coding_compact_precompute_sidecar_save(path, &sc));
    assert(coding_compact_precompute_invalidate_session("sess-valid", msgs, 6));
    assert(access(path, F_OK) != 0);

    assert(coding_compact_precompute_sidecar_save(path, &sc));
    coding_compact_precompute_purge_session("sess-valid");
    assert(access(path, F_OK) != 0);

    char* p2 = coding_compact_precompute_sidecar_path("sess-other");
    assert(coding_compact_precompute_sidecar_save(p2, &sc));
    coding_compact_precompute_purge_all();
    assert(access(p2, F_OK) != 0);

    free(p2);
    free(path);
    coding_compact_sidecar_free(&sc);
    free(big);
    unsetenv("PICO_AGENT_HOME");
    printf("[PASS] sidecar bounds/fingerprint validation and purge lifecycle\n");
}

static void
test_active_read_exemption(void)
{
    csilk_ai_tool_call_t calls[5];
    memset(calls, 0, sizeof(calls));
    calls[0] = (csilk_ai_tool_call_t){.id = "r1", .name = "read_file", .arguments = "{\"path\":\"src/a.c\"}"};
    calls[1] = (csilk_ai_tool_call_t){.id = "r2", .name = "read_file", .arguments = "{\"path\":\"src/a.c\"}"};
    calls[2] = (csilk_ai_tool_call_t){.id = "r3", .name = "read_file", .arguments = "{\"path\":\"src/b.c\"}"};
    calls[3] = (csilk_ai_tool_call_t){
        .id = "e1", .name = "edit_file", .arguments = "{\"path\":\"src/a.c\",\"old_text\":\"x\",\"new_text\":\"y\"}"};

    char* big_a1 = big_text(3000, 'a');
    char* big_a2 = big_text(3000, 'A');
    char* big_b1 = big_text(3000, 'b');
    char* big_e1 = big_text(3000, 'E');
    char* big_r2 = big_text(3000, 'R');

    csilk_ai_message_t msgs[14];
    memset(msgs, 0, sizeof(msgs));
    msgs[0] = (csilk_ai_message_t){.role = "system", .content = "sys"};
    msgs[1] = (csilk_ai_message_t){.role = "user", .content = "task"};
    msgs[2] = (csilk_ai_message_t){.role = "assistant", .content = "", .tool_calls = &calls[0], .tool_call_count = 1};
    msgs[3] = (csilk_ai_message_t){.role = "tool", .content = big_a1, .tool_call_id = "r1"};
    msgs[4] = (csilk_ai_message_t){.role = "assistant", .content = "", .tool_calls = &calls[1], .tool_call_count = 1};
    msgs[5] = (csilk_ai_message_t){.role = "tool", .content = big_a2, .tool_call_id = "r2"};
    msgs[6] = (csilk_ai_message_t){.role = "assistant", .content = "", .tool_calls = &calls[2], .tool_call_count = 1};
    msgs[7] = (csilk_ai_message_t){.role = "tool", .content = big_b1, .tool_call_id = "r3"};
    msgs[8] = (csilk_ai_message_t){.role = "assistant", .content = "", .tool_calls = &calls[3], .tool_call_count = 1};
    msgs[9] = (csilk_ai_message_t){.role = "tool", .content = big_e1, .tool_call_id = "e1"};
    msgs[10] = (csilk_ai_message_t){.role = "assistant", .content = big_r2};
    msgs[11] = (csilk_ai_message_t){.role = "user", .content = "continue"};
    msgs[12] = (csilk_ai_message_t){.role = "assistant", .content = "ok"};
    msgs[13] = (csilk_ai_message_t){.role = "user", .content = "thanks"};

    /* Deep-copy mutable content pointers for tool results; static strings are
     * fine since micro compaction only frees messages it rewrites (all in the
     * prune window are heap-owned below). */
    size_t mc = 14;
    size_t pruned = coding_compact_micro_ai_messages(msgs, mc, 2, 1024, NULL, NULL, NULL);
    assert(pruned >= 2);
    /* Latest read of actively edited src/a.c is exempt (index 5). */
    assert(strlen(msgs[5].content) == 3000);
    /* Older read of src/a.c and other file src/b.c are stubbed. */
    assert(strstr(msgs[3].content, "[micro-compacted tool output:") != NULL);
    assert(strstr(msgs[7].content, "[micro-compacted tool output:") != NULL);
    /* Last edit result (still in hot window? index 9 < prune_end 12) is not a
     * read and may be folded normally. */
    (void)big_e1;
    (void)big_r2;
    /* Ownership after the committed prune: the stubbed slots (3, 7, 9) now
     * own freshly allocated stub strings (their original heap contents were
     * freed by coding_compact_micro_ai_messages), while the exempt read
     * (index 5 = big_a2) and the out-of-window assistant message (index 10 =
     * big_r2) are still owned by this test. Free exactly those; freeing the
     * original big_a1/big_b1/big_e1 again would be a double free (CI ASan
     * leak report: 2x3001 + 3x592 bytes). */
    free((void*)msgs[3].content);
    free((void*)msgs[7].content);
    free((void*)msgs[9].content);
    free(big_a2);
    free(big_r2);
    printf("[PASS] active-read exemption keeps latest read of edited files\n");
}

static void
test_giant_turn_split(void)
{
    csilk_ai_tool_call_t calls[4];
    memset(calls, 0, sizeof(calls));
    csilk_ai_message_t msgs[12];
    memset(msgs, 0, sizeof(msgs));
    char* big = big_text(5000, 'z');
    msgs[0] = (csilk_ai_message_t){.role = "system", .content = "sys"};
    msgs[1] = (csilk_ai_message_t){.role = "user", .content = "giant task"};
    size_t idx = 2;
    for (int i = 0; i < 4; i++) {
        char id[8];
        snprintf(id, sizeof(id), "c%d", i);
        calls[i] = (csilk_ai_tool_call_t){
            .id = strdup(id), .name = "read_file", .arguments = "{\"path\":\"big.c\"}"};
        msgs[idx++] = (csilk_ai_message_t){
            .role = "assistant", .content = "step", .tool_calls = &calls[i], .tool_call_count = 1};
        msgs[idx++] = (csilk_ai_message_t){
            .role = "tool", .content = big, .tool_call_id = calls[i].id};
    }
    msgs[idx++] = (csilk_ai_message_t){.role = "assistant", .content = big};
    msgs[idx++] = (csilk_ai_message_t){.role = "user", .content = "tail"};

    size_t mc = idx;
    coding_compact_options_t opts;
    coding_compact_options_init(&opts);
    opts.trigger = CODING_COMPACT_TRIGGER_MID_TURN;
    opts.keep_recent_tokens = 200;
    opts.keep_min_messages = 2;
    opts.allow_llm = false;
    opts.run_hooks = false;

    size_t tokens_before = coding_compact_estimate_ai_messages_tokens(msgs, mc);
    size_t summarize_end = 0;
    bool   giant = false;
    assert(coding_compact_compute_precompute_target_ai(
        msgs, mc, 1, tokens_before, &opts, &summarize_end, &giant));
    assert(summarize_end > 1 && summarize_end < mc);
    assert(coding_compact_split_is_safe_ai(msgs, mc, summarize_end));
    assert(giant);
    /* Tail must start with a complete message and include the last tool step
     * or the final assistant/user tail without orphaning tool results. */
    assert(strcmp(msgs[summarize_end].role, "tool") != 0);
    assert(strstr(msgs[summarize_end].role, "assistant") != NULL ||
           strcmp(msgs[summarize_end].role, "user") == 0);
    /* Unsafe split before a tool result is rejected. */
    assert(!coding_compact_split_is_safe_ai(msgs, mc, 3));

    for (int i = 0; i < 4; i++) {
        free(calls[i].id);
    }
    free(big);
    printf("[PASS] giant-turn precompute split uses safe step boundaries\n");
}

static void
test_cold_cache_policy(void)
{
    assert(coding_compact_cache_is_cold(0, 0, false, 0));
    assert(!coding_compact_cache_is_cold(0, 0, false, 100));
    assert(!coding_compact_cache_is_cold(100000, 100000 + 299999, true, 100));
    assert(coding_compact_cache_is_cold(100000, 100000 + 300000, true, 100));
    assert(!coding_compact_cache_is_cold(200000, 100000, true, 100));
    assert(coding_compact_cold_fold_threshold_tokens(200000, 0) >= 2000);
    size_t hot = coding_compact_cold_fold_threshold_tokens(200000, 190000);
    size_t cold = coding_compact_cold_fold_threshold_tokens(200000, 0);
    assert(hot <= cold);
    printf("[PASS] cold-cache policy helpers\n");
}

int
main(void)
{
    test_semantic_fingerprint();
    test_sidecar_roundtrip_and_corruption();
    test_sidecar_validation_and_purge();
    test_active_read_exemption();
    test_giant_turn_split();
    test_cold_cache_policy();
    printf("ALL compact lifecycle unit tests PASSED\n");
    return 0;
}
