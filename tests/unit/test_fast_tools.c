#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_output_sanitizer.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/sandbox/coding_sandbox_exec_policy.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/coding/tools/coding_tools_search_priv.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/risk.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/runtime/loop_internal.h"
#include "services/ai/tools/registry.h"
#include "services/ai/trace/trace.h"
#include "common/db.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void
write_text(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(content);
    assert(fwrite(content, 1, len, fp) == len);
    fclose(fp);
}

static char*
call_tool(const ai_tool_context_t* ctx, const char* name, const char* args_json)
{
    const ai_tool_t* t = ai_tool_find(name);
    assert(t != NULL);
    csilk_json_t* args = csilk_json_parse(args_json);
    assert(args != NULL);
    char* out = t->execute(t, ctx, args);
    csilk_json_free(args);
    assert(out != NULL);
    return out;
}

static void
test_p0_update_plan_parallel(void)
{
    const ai_tool_t* up = ai_tool_find("update_plan");
    const ai_tool_t* rf = ai_tool_find("read_file");
    assert(up != NULL && rf != NULL);
    assert(up->parallel_safe == true);
    assert(rf->parallel_safe == true);

    bool                   elig[3] = {true, true, true};
    ai_tool_dispatch_run_t runs[3];
    size_t                 rc = ai_loop_partition_tool_runs(elig, 3, runs);
    assert(rc == 1 && runs[0].parallel && runs[0].count == 3);
    printf("[PASS] test_p0_update_plan_parallel\n");
}

static void
test_p0_search_modes_and_spill(const char* ws)
{
    char p1[512];
    char p2[512];
    char p3[512];
    snprintf(p1, sizeof(p1), "%s/alpha.txt", ws);
    snprintf(p2, sizeof(p2), "%s/beta.txt", ws);
    snprintf(p3, sizeof(p3), "%s/many.txt", ws);

    write_text(p1, "NEEDLE one\nhello\nNEEDLE two\nstart_ml\nmiddle_ml\nend_ml\n");
    write_text(p2, "NEEDLE three\nnothing\n");

    FILE* fp = fopen(p3, "wb");
    assert(fp != NULL);
    for (int i = 1; i <= 40; i++) {
        fprintf(fp, "OVERFLOW_LINE_%02d payload\n", i);
    }
    fclose(fp);

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    /* count mode */
    char* r_cnt = call_tool(&ctx, "search_files",
                            "{\"pattern\":\"NEEDLE\",\"output_mode\":\"count\"}");
    csilk_json_t* j_cnt = csilk_json_parse(r_cnt);
    assert(j_cnt != NULL);
    assert(strcmp(csilk_json_get_string(j_cnt, "output_mode"), "count") == 0);
    assert((int)db_get_int(j_cnt, "total_matches") == 3);
    assert(csilk_json_array_size(csilk_json_get_array(j_cnt, "matches")) == 2);
    csilk_json_free(j_cnt);
    free(r_cnt);

    /* files_with_matches mode */
    char* r_f = call_tool(&ctx, "search_files",
                          "{\"pattern\":\"NEEDLE\",\"output_mode\":\"files_with_matches\"}");
    csilk_json_t* j_f = csilk_json_parse(r_f);
    assert(j_f != NULL);
    assert(strcmp(csilk_json_get_string(j_f, "output_mode"), "files_with_matches") == 0);
    assert(csilk_json_array_size(csilk_json_get_array(j_f, "matches")) == 2);
    csilk_json_free(j_f);
    free(r_f);

    /* multiline mode */
    char* r_ml = call_tool(&ctx, "search_files",
                           "{\"pattern\":\"start_ml.*end_ml\",\"multiline\":true}");
    csilk_json_t* j_ml = csilk_json_parse(r_ml);
    assert(j_ml != NULL);
    assert(csilk_json_array_size(csilk_json_get_array(j_ml, "matches")) >= 1);
    csilk_json_free(j_ml);
    free(r_ml);

    /* truncation spill_path */
    char* r_sp = call_tool(&ctx, "search_files",
                           "{\"pattern\":\"OVERFLOW_LINE_\",\"max_results\":5}");
    csilk_json_t* j_sp = csilk_json_parse(r_sp);
    assert(j_sp != NULL);
    assert(csilk_json_as_bool(csilk_json_get(j_sp, "truncated"), false) == true);
    const char* spill_path = csilk_json_get_string(j_sp, "spill_path");
    assert(spill_path != NULL && spill_path[0] != '\0');
    FILE* sfp = fopen(spill_path, "rb");
    assert(sfp != NULL);
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, sfp);
    fclose(sfp);
    buf[n] = '\0';
    assert(strstr(buf, "OVERFLOW_LINE_40") != NULL);
    unlink(spill_path);
    csilk_json_free(j_sp);
    free(r_sp);

    printf("[PASS] test_p0_search_modes_and_spill\n");
}

static void
test_p0_search_context_lines(const char* ws)
{
    char p1[512];
    snprintf(p1, sizeof(p1), "%s/ctx.txt", ws);
    write_text(p1, "alpha\nbeta\ngamma_target\ndelta\nepsilon\n");

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    /* Exact 5 entries (lines 1..5): 1,2,4,5 context=true; 3 context=false. */
    char* r = call_tool(&ctx, "search_files",
                        "{\"pattern\":\"gamma_target\",\"context_lines\":2,\"glob\":\"ctx.txt\"}");
    csilk_json_t* j = csilk_json_parse(r);
    assert(j != NULL);
    const csilk_json_t* arr = csilk_json_get_array(j, "matches");
    assert(arr != NULL && csilk_json_array_size(arr) == 5);
    static const char* const k_expected[5] = {
        "alpha", "beta", "gamma_target", "delta", "epsilon",
    };
    for (size_t i = 0; i < 5; i++) {
        const csilk_json_t* m = csilk_json_array_get(arr, i);
        const char*         txt = csilk_json_get_string(m, "text");
        int                 ln = (int)db_get_int(m, "line");
        bool                is_ctx = csilk_json_as_bool(csilk_json_get(m, "context"), false);
        assert(ln == (int)(i + 1));
        assert(txt && strcmp(txt, k_expected[i]) == 0);
        assert(is_ctx == (i != 2));
    }
    csilk_json_free(j);
    free(r);

    /* Filenames containing `-<digits>-` must not be truncated or misclassified as context. */
    char pd1[512];
    char pd2[512];
    snprintf(pd1, sizeof(pd1), "%s/report-2026-final.txt", ws);
    snprintf(pd2, sizeof(pd2), "%s/v-0-test.txt", ws);
    write_text(pd1, "pre_d1\ngamma_dash one\npost_d1\n");
    write_text(pd2, "pre_d2\ngamma_dash two\npost_d2\n");

    char* rd = call_tool(&ctx, "search_files",
                         "{\"pattern\":\"gamma_dash\",\"context_lines\":1}");
    csilk_json_t* jd = csilk_json_parse(rd);
    assert(jd != NULL);
    const csilk_json_t* arrd = csilk_json_get_array(jd, "matches");
    assert(arrd != NULL && csilk_json_array_size(arrd) == 6);
    int saw_d1_match = 0;
    int saw_d2_match = 0;
    for (size_t i = 0; i < csilk_json_array_size(arrd); i++) {
        const csilk_json_t* m = csilk_json_array_get(arrd, i);
        const char*         file = csilk_json_get_string(m, "file");
        int                 ln = (int)db_get_int(m, "line");
        bool                is_ctx = csilk_json_as_bool(csilk_json_get(m, "context"), false);
        assert(file != NULL);
        if (strstr(file, "report-2026-final.txt") != NULL) {
            if (ln == 2 && !is_ctx) {
                saw_d1_match++;
            } else {
                assert(is_ctx && (ln == 1 || ln == 3));
            }
        } else if (strstr(file, "v-0-test.txt") != NULL) {
            if (ln == 2 && !is_ctx) {
                saw_d2_match++;
            } else {
                assert(is_ctx && (ln == 1 || ln == 3));
            }
        } else {
            assert(0 && "unexpected misparsed filename");
        }
    }
    assert(saw_d1_match == 1 && saw_d2_match == 1);
    csilk_json_free(jd);
    free(rd);

    /* Direct fallback tests: multi-match before/after context, binary file, exact max_results. */
    char pfb[512];
    snprintf(pfb, sizeof(pfb), "%s/fb_ctx.txt", ws);
    write_text(pfb,
               "L1\nL2 MATCH_A\nL3\nL4\nL5\nL6\n"
               "L7\nL8\nL9 MATCH_B\nL10\nL11\nL12\n");
    csilk_json_t* fb_matches = csilk_json_array();
    int           fb_found = 0;
    int           fb_total = 0;
    bool          fb_trunc = false;
    coding_search_fallback_walk(ws,
                                pfb,
                                "MATCH_",
                                false,
                                false,
                                false,
                                SEARCH_MODE_CONTENT,
                                2,
                                1,
                                50,
                                &fb_found,
                                &fb_total,
                                &fb_trunc,
                                fb_matches,
                                -1,
                                0,
                                NULL,
                                NULL,
                                0);
    static const int k_fb_lines[9] = {1, 2, 3, 4, 7, 8, 9, 10, 11};
    static const bool k_fb_is_ctx[9] = {true, false, true, true, true, true, false, true, true};
    static const char* const k_fb_texts[9] = {
        "L1", "L2 MATCH_A", "L3", "L4", "L7", "L8", "L9 MATCH_B", "L10", "L11",
    };
    assert(fb_total == 2);
    assert(fb_trunc == false);
    assert(csilk_json_array_size(fb_matches) == 9);
    for (size_t i = 0; i < 9; i++) {
        const csilk_json_t* m = csilk_json_array_get(fb_matches, i);
        assert((int)db_get_int(m, "line") == k_fb_lines[i]);
        assert(csilk_json_as_bool(csilk_json_get(m, "context"), false) == k_fb_is_ctx[i]);
        assert(strcmp(csilk_json_get_string(m, "text"), k_fb_texts[i]) == 0);
    }
    csilk_json_free(fb_matches);

    /* Binary file with match before NUL byte must not emit trailing context. */
    char pbin[512];
    snprintf(pbin, sizeof(pbin), "%s/fb_bin.dat", ws);
    FILE* bfp = fopen(pbin, "wb");
    assert(bfp != NULL);
    const char bin_data[] = "pre\nMATCH_BIN\n\0after\n";
    assert(fwrite(bin_data, 1, sizeof(bin_data) - 1, bfp) == sizeof(bin_data) - 1);
    fclose(bfp);
    csilk_json_t* bin_matches = csilk_json_array();
    int           bin_found = 0;
    int           bin_total = 0;
    bool          bin_trunc = false;
    coding_search_fallback_walk(ws,
                                pbin,
                                "MATCH_BIN",
                                false,
                                false,
                                false,
                                SEARCH_MODE_CONTENT,
                                2,
                                1,
                                50,
                                &bin_found,
                                &bin_total,
                                &bin_trunc,
                                bin_matches,
                                -1,
                                0,
                                NULL,
                                NULL,
                                0);
    for (size_t i = 0; i < csilk_json_array_size(bin_matches); i++) {
        const csilk_json_t* m = csilk_json_array_get(bin_matches, i);
        const char*         txt = csilk_json_get_string(m, "text");
        assert(!txt || strstr(txt, "after") == NULL);
    }
    csilk_json_free(bin_matches);

    /* Exact max_results match count must keep truncated == false. */
    csilk_json_t* exact_matches = csilk_json_array();
    int           exact_found = 0;
    int           exact_total = 0;
    bool          exact_trunc = false;
    coding_search_fallback_walk(ws,
                                pfb,
                                "MATCH_",
                                false,
                                false,
                                false,
                                SEARCH_MODE_CONTENT,
                                0,
                                1,
                                2,
                                &exact_found,
                                &exact_total,
                                &exact_trunc,
                                exact_matches,
                                -1,
                                0,
                                NULL,
                                NULL,
                                0);
    assert(exact_found == 2 && exact_total == 2 && exact_trunc == false);
    csilk_json_free(exact_matches);

    printf("[PASS] test_p0_search_context_lines\n");
}

static void
test_p0_search_paths_array(const char* ws)
{
    char dir_a[512];
    char dir_b[512];
    char f_a[512];
    char f_b[512];
    char f_root[512];
    snprintf(dir_a, sizeof(dir_a), "%s/pa", ws);
    snprintf(dir_b, sizeof(dir_b), "%s/pb", ws);
    assert(mkdir(dir_a, 0755) == 0);
    assert(mkdir(dir_b, 0755) == 0);
    snprintf(f_a, sizeof(f_a), "%s/pa/f1.txt", ws);
    snprintf(f_b, sizeof(f_b), "%s/pb/f2.txt", ws);
    snprintf(f_root, sizeof(f_root), "%s/root.txt", ws);
    write_text(f_a, "needle_a1\nno_match\n");
    write_text(f_b, "other\nneedle_b1\n");
    write_text(f_root, "needle_root\n");

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    /* `paths` must search each listed target (file or dir) in one call, matching the
     * batch capability file_outline already has. Guards against regressing to the
     * single-`path` behaviour that forced one shell_exec per file. */
    char* r = call_tool(&ctx, "search_files",
                        "{\"pattern\":\"needle\",\"paths\":[\"pa/f1.txt\",\"pb/f2.txt\",\"root.txt\"]}");
    csilk_json_t* j = csilk_json_parse(r);
    assert(j != NULL);
    const csilk_json_t* arr = csilk_json_get_array(j, "matches");
    assert(arr != NULL);
    bool saw_a = false;
    bool saw_b = false;
    bool saw_root = false;
    for (size_t i = 0; i < csilk_json_array_size(arr); i++) {
        const csilk_json_t* m = csilk_json_array_get(arr, i);
        const char*        file = csilk_json_get_string(m, "file");
        if (!file) {
            continue;
        }
        if (strstr(file, "f1.txt")) {
            saw_a = true;
        } else if (strstr(file, "f2.txt")) {
            saw_b = true;
        } else if (strstr(file, "root.txt")) {
            saw_root = true;
        }
    }
    assert(saw_a && saw_b && saw_root);
    csilk_json_free(j);
    free(r);

    /* Empty `paths` must fall back to `path` (single-target shorthand). */
    char* r2 = call_tool(&ctx, "search_files",
                         "{\"pattern\":\"needle\",\"paths\":[],\"path\":\"pa\"}");
    csilk_json_t* j2 = csilk_json_parse(r2);
    assert(j2 != NULL);
    const csilk_json_t* arr2 = csilk_json_get_array(j2, "matches");
    assert(arr2 != NULL && csilk_json_array_size(arr2) >= 1);
    csilk_json_free(j2);
    free(r2);

    /* 20 paths with all optional rg flags enabled must not truncate argv. */
    char dir20[512];
    snprintf(dir20, sizeof(dir20), "%s/p20", ws);
    assert(mkdir(dir20, 0755) == 0);
    char args20[4096];
    int  pos = snprintf(args20,
                        sizeof(args20),
                        "{\"pattern\":\"TWENTY_HIT\",\"case_insensitive\":true,"
                        "\"literal\":true,\"context_lines\":1,\"sort_by\":\"mtime\","
                        "\"glob\":\"*.txt\",\"paths\":[");
    for (int i = 0; i < 20; i++) {
        char fp[576];
        snprintf(fp, sizeof(fp), "%s/p%02d.txt", dir20, i);
        write_text(fp, "before\ntwenty_hit line\nafter\n");
        pos += snprintf(args20 + pos, sizeof(args20) - (size_t)pos, "%s\"p20/p%02d.txt\"",
                        i == 0 ? "" : ",", i);
    }
    snprintf(args20 + pos, sizeof(args20) - (size_t)pos, "],\"max_results\":200}");
    char*         r20 = call_tool(&ctx, "search_files", args20);
    csilk_json_t* j20 = csilk_json_parse(r20);
    assert(j20 != NULL);
    const csilk_json_t* arr20 = csilk_json_get_array(j20, "matches");
    assert(arr20 != NULL);
    bool seen20[20] = {false};
    for (size_t i = 0; i < csilk_json_array_size(arr20); i++) {
        const csilk_json_t* m = csilk_json_array_get(arr20, i);
        const char*         file = csilk_json_get_string(m, "file");
        if (!file) {
            continue;
        }
        for (int k = 0; k < 20; k++) {
            char tok[32];
            snprintf(tok, sizeof(tok), "p%02d.txt", k);
            if (strstr(file, tok)) {
                seen20[k] = true;
            }
        }
    }
    for (int k = 0; k < 20; k++) {
        assert(seen20[k]);
    }
    csilk_json_free(j20);
    free(r20);

    /* Path traversal inside `paths` must return an error. */
    char*         rerr = call_tool(&ctx, "search_files",
                                   "{\"pattern\":\"needle\",\"paths\":[\"pa/f1.txt\",\"../escape.txt\"]}");
    csilk_json_t* jerr = csilk_json_parse(rerr);
    assert(jerr != NULL && csilk_json_get_string(jerr, "error") != NULL);
    csilk_json_free(jerr);
    free(rerr);

    printf("[PASS] test_p0_search_paths_array\n");
}

/* -------------------------------------------------------------------------- */
/* Regression tests for the three fallback-engine defects fixed together:     */
/*  1. spill budget underflow (size_t wrap -> OOB read when the spill file    */
/*     is nearly full),                                                     */
/*  2. multiline whole-file matching losing the match span (REG_NOSUB gave   */
/*     zeroed offsets, so the preview text and line number were wrong),      */
/*  3. find_files .gitignore stack not propagating a subdirectory's own      */
/*     .gitignore to its descendants.                                        */
/* -------------------------------------------------------------------------- */

/* Spill entry clamping: when the remaining budget cannot fit the text, the
 * write must clamp (or skip) — never wrap size_t and read out of bounds.
 * Runs under ASan in the sanitize CI leg, which is what catches the OOB. */
static void
test_p0_search_spill_budget_clamp(void)
{
    char spill_tmpl[] = "/tmp/pico-spillclamp-XXXXXX";
    int  fd = mkstemp(spill_tmpl);
    assert(fd >= 0);

    /* Case A: budget nearly full, text much larger than the remainder.
     * Old code computed remaining - tlen - 2 and wrapped to a huge size_t. */
    size_t        bytes = 0;
    size_t        maxb  = 64;
    bytes               = maxb - 2; /* only 2 bytes left */
    size_t      written = coding_search_spill_append_entry(
             fd, "/some/long/path/file.txt", 42, "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", maxb, &bytes);
    assert(written <= 2);
    assert(bytes <= maxb);

    /* Case B: zero remaining budget -> nothing written, counter untouched. */
    bytes   = maxb;
    written = coding_search_spill_append_entry(fd, "f.txt", 1, "text", maxb, &bytes);
    assert(written == 0 && bytes == maxb);

    /* Case C: comfortable budget -> full "<file>:<line>:<text>\n" written. */
    bytes   = 0;
    maxb    = 4096;
    written = coding_search_spill_append_entry(fd, "a.txt", 7, "hello spill", maxb, &bytes);
    assert(written == strlen("a.txt:7:hello spill\n"));
    assert(bytes == written);

    /* Case D: fd < 0 is a safe no-op. */
    bytes   = 0;
    written = coding_search_spill_append_entry(-1, "a.txt", 1, "x", 4096, &bytes);
    assert(written == 0 && bytes == 0);

    close(fd);
    unlink(spill_tmpl);
    printf("[PASS] test_p0_search_spill_budget_clamp\n");
}

/* Multiline whole-file matching must report the matched span (not a zeroed
 * REG_NOSUB offset) and the correct starting line. Driven through the public
 * fallback walk so it also covers the rg-less host path. */
static void
test_p0_search_multiline_span(const char* ws)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/ml_span.txt", ws);
    write_text(p, "head line\nstart_ml\nmiddle line\nend_ml tail\ntrailer\n");

    csilk_json_t* m = csilk_json_array();
    int           found = 0;
    int           total = 0;
    bool          trunc = false;
    coding_search_fallback_walk(ws,
                                p,
                                "start_ml.*end_ml",
                                false,
                                true, /* multiline */
                                false,
                                SEARCH_MODE_CONTENT,
                                0,
                                1,
                                50,
                                &found,
                                &total,
                                &trunc,
                                m,
                                -1,
                                0,
                                NULL,
                                NULL,
                                0);
    assert(found == 1 && total == 1 && !trunc);
    assert(csilk_json_array_size(m) == 1);
    const csilk_json_t* e = csilk_json_array_get(m, 0);
    assert(e != NULL);
    /* Match starts on line 2 (after "head line\n"). */
    assert((int)db_get_int(e, "line") == 2);
    const char* txt = csilk_json_get_string(e, "text");
    assert(txt != NULL);
    /* The preview must contain the actual matched span, newlines flattened
     * to spaces — not an empty string from zeroed REG_NOSUB offsets. */
    assert(strstr(txt, "start_ml") != NULL);
    assert(strstr(txt, "end_ml") != NULL);
    assert(strchr(txt, '\n') == NULL);
    csilk_json_free(m);

    /* A multiline pattern that does NOT match must report nothing (the old
     * zeroed-offset path could emit a bogus empty-span entry). */
    csilk_json_t* m2 = csilk_json_array();
    int           f2 = 0;
    int           t2 = 0;
    bool          tr2 = false;
    coding_search_fallback_walk(ws,
                                p,
                                "start_ml.*NOPE_END",
                                false,
                                true,
                                false,
                                SEARCH_MODE_CONTENT,
                                0,
                                1,
                                50,
                                &f2,
                                &t2,
                                &tr2,
                                m2,
                                -1,
                                0,
                                NULL,
                                NULL,
                                0);
    assert(f2 == 0 && csilk_json_array_size(m2) == 0);
    csilk_json_free(m2);
    printf("[PASS] test_p0_search_multiline_span\n");
}

static bool
check_shell_parallel_json(const char* args_json)
{
    csilk_json_t* j = csilk_json_parse(args_json);
    assert(j != NULL);
    bool ok = coding_exec_policy_shell_parallel_eligible(j);
    csilk_json_free(j);
    return ok;
}

static void
test_p0_shell_parallel_dispatch(const char* ws)
{
    /* Eligibility classifier checks */
    assert(check_shell_parallel_json("{\"command\":\"ls\"}") == true);
    assert(check_shell_parallel_json("{\"command\":\"git status\"}") == true);
    assert(check_shell_parallel_json("{\"cmd\":\"cat foo.txt\"}") == true);

    assert(check_shell_parallel_json("{\"command\":\"ls && pwd\"}") == false);
    assert(check_shell_parallel_json("{\"command\":\"ls > out\"}") == false);
    assert(check_shell_parallel_json("{\"command\":\"rm -f a\"}") == false);
    assert(check_shell_parallel_json("{\"command\":\"ls\",\"allow_network\":true}") == false);
    assert(check_shell_parallel_json("{\"command\":\"ls\",\"sandbox_permissions\":\"require_escalated\"}") == false);
    assert(check_shell_parallel_json("{\"command\":\"ls\",\"login\":true}") == false);

    ai_exec_policy_rule_t rule;
    memset(&rule, 0, sizeof(rule));
    snprintf(rule.prefix, sizeof(rule.prefix), "ls");
    rule.action = AI_EXEC_RULE_PROMPT;
    coding_exec_policy_set_rules(&rule, 1);
    assert(check_shell_parallel_json("{\"command\":\"ls\"}") == false);
    coding_exec_policy_clear_rules();
    assert(check_shell_parallel_json("{\"command\":\"ls\"}") == true);

    /* Mixed dispatch: parallel read-only shell_exec + serial apply_patch barrier + read-back */
    char pdir[512];
    char pf1[576];
    char pf2[576];
    snprintf(pdir, sizeof(pdir), "%s/shpar", ws);
    assert(mkdir(pdir, 0755) == 0);
    snprintf(pf1, sizeof(pf1), "%s/f1.txt", pdir);
    snprintf(pf2, sizeof(pf2), "%s/f2.txt", pdir);
    write_text(pf1, "v1-old\n");
    write_text(pf2, "v2-const\n");

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = 1;
    rctx.session_id = 77;
    rctx.enable_coding_tools = true;
    snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", pdir);
    rctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;
    rctx.approval_policy = AI_APPROVAL_NEVER;

    csilk_ai_tool_call_t calls[4] = {
        {.id = (char*)"s1", .name = (char*)"shell_exec", .arguments = (char*)"{\"command\":\"cat f1.txt\"}"},
        {.id = (char*)"s2", .name = (char*)"shell_exec", .arguments = (char*)"{\"command\":\"cat f2.txt\"}"},
        {.id = (char*)"s3",
         .name = (char*)"apply_patch",
         .arguments = (char*)"{\"path\":\"f1.txt\",\"old_text\":\"v1-old\",\"new_text\":\"v1-new\"}"},
        {.id = (char*)"s4", .name = (char*)"shell_exec", .arguments = (char*)"{\"command\":\"cat f1.txt\"}"},
    };
    csilk_json_t*       tc_record = csilk_json_array();
    uint64_t            seen[LOOP_DUP_CALL_SLOTS];
    size_t              seen_count = 0;
    csilk_ai_message_t* msgs = NULL;
    size_t              mc = 0;

    loop_dispatch_mixed_tools(NULL,
                              &rctx,
                              calls,
                              4,
                              NULL,
                              NULL,
                              NULL,
                              tc_record,
                              seen,
                              &seen_count,
                              &msgs,
                              &mc);
    assert(mc == 4);
    assert(strcmp(msgs[0].tool_call_id, "s1") == 0);
    assert(strstr(msgs[0].content, "v1-old") != NULL);
    assert(strcmp(msgs[1].tool_call_id, "s2") == 0);
    assert(strstr(msgs[1].content, "v2-const") != NULL);
    assert(strcmp(msgs[2].tool_call_id, "s3") == 0);
    assert(strstr(msgs[2].content, "error") == NULL);
    assert(strcmp(msgs[3].tool_call_id, "s4") == 0);
    assert(strstr(msgs[3].content, "duplicate_call") == NULL);
    assert(strstr(msgs[3].content, "v1-new") != NULL);

    for (size_t i = 0; i < mc; i++) {
        free((void*)msgs[i].content);
        free((void*)msgs[i].tool_call_id);
    }
    free(msgs);
    csilk_json_free(tc_record);
    ai_runtime_context_free(&rctx);

    printf("[PASS] test_p0_shell_parallel_dispatch\n");
}

static void
test_p0_prompt_hygiene(const char* ws)
{
    char* prompt = coding_build_workspace_prompt(ws, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST);
    assert(prompt != NULL);
    assert(strstr(prompt, "file_outline") != NULL);
    assert(strstr(prompt, "spill_path") != NULL);
    assert(strstr(prompt, "never spend a turn calling `update_plan` alone") != NULL);
    assert(strstr(prompt, "output_mode") != NULL);
    /* Progress-update cadence: one-sentence plan up front, then only on events */
    assert(strstr(prompt, "[PROGRESS UPDATES]") != NULL);
    assert(strstr(prompt, "four or five consecutive steps") != NULL);
    /* Exploration must use parallel read-only tools, not serialized shell grep/sed */
    assert(strstr(prompt, "Explore with parallel read-only tools, never shell") != NULL);
    assert(strstr(prompt, "`search_files` (with `paths` for multiple targets") != NULL);
    const char* inst_pos = strstr(prompt, "[CODING AGENT INSTRUCTIONS]");
    const char* env_pos = strstr(prompt, "<environment_context>");
    assert(inst_pos != NULL && env_pos != NULL && inst_pos < env_pos);
    free(prompt);
    printf("[PASS] test_p0_prompt_hygiene\n");
}

static void
test_p1a_file_outline_and_ranges(const char* ws)
{
    char pc[512], ppy[512], pts[512], pmd[512], pjs[512];
    snprintf(pc, sizeof(pc), "%s/sample.c", ws);
    snprintf(ppy, sizeof(ppy), "%s/sample.py", ws);
    snprintf(pts, sizeof(pts), "%s/sample.ts", ws);
    snprintf(pmd, sizeof(pmd), "%s/sample.md", ws);
    snprintf(pjs, sizeof(pjs), "%s/sample.json", ws);

    write_text(pc,
               "/* ---- Helpers ---- */\n"
               "typedef struct {\n"
               "    int x;\n"
               "} point_t;\n"
               "\n"
               "static int\n"
               "compute_sum(int a, int b)\n"
               "{\n"
               "    return a + b;\n"
               "}\n"
               "\n"
               "int main(void) {\n"
               "    return compute_sum(1, 2);\n"
               "}\n");
    write_text(ppy,
               "class Worker:\n"
               "    def run(self):\n"
               "        return 1\n"
               "\n"
               "async def fetch():\n"
               "    return 2\n");
    write_text(pts,
               "export interface Config {\n"
               "  port: number;\n"
               "}\n"
               "export const start = () => {\n"
               "  return true;\n"
               "};\n");
    write_text(pmd,
               "# Title\n"
               "intro\n"
               "```sh\n"
               "# not a heading\n"
               "```\n"
               "## Details\n"
               "more\n");
    write_text(pjs,
               "{\n"
               "  \"name\": \"pico\",\n"
               "  \"meta\": {\n"
               "    \"v\": 1\n"
               "  }\n"
               "}\n");

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    assert(ai_tool_coding_is_coding_tool("file_outline"));
    assert(ai_permission_get_level("file_outline") == AI_PERM_READ);
    assert(ai_risk_assess("file_outline", NULL) == AI_RISK_READ_ONLY);
    coding_exec_policy_eval_t ev;
    coding_exec_policy_evaluate(
        "file_outline", NULL, AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, NULL, &ev);
    assert(ev.is_safe_readonly && !ev.needs_approval);

    char* r_out = call_tool(
        &ctx,
        "file_outline",
        "{\"paths\":[\"sample.c\",\"sample.py\",\"sample.ts\",\"sample.md\",\"sample.json\"]}");
    csilk_json_t* j_out = csilk_json_parse(r_out);
    assert(j_out != NULL);
    assert((int)db_get_int(j_out, "count") == 5);
    const csilk_json_t* files = csilk_json_get_array(j_out, "files");
    assert(files && csilk_json_array_size(files) == 5);

    /* C symbols include point_t, compute_sum, main */
    const csilk_json_t* f_c = csilk_json_array_get(files, 0);
    const csilk_json_t* c_syms = csilk_json_get_array(f_c, "symbols");
    bool saw_pt = false, saw_sum = false, saw_main = false;
    for (size_t i = 0; i < csilk_json_array_size(c_syms); i++) {
        const csilk_json_t* s = csilk_json_array_get(c_syms, i);
        const char* nm = csilk_json_get_string(s, "name");
        if (nm && strcmp(nm, "point_t") == 0) saw_pt = true;
        if (nm && strcmp(nm, "compute_sum") == 0) {
            saw_sum = true;
            assert((int)db_get_int(s, "end_line") == 10);
        }
        if (nm && strcmp(nm, "main") == 0) saw_main = true;
    }
    assert(saw_pt && saw_sum && saw_main);

    /* Python has Worker, run, fetch */
    const csilk_json_t* f_py = csilk_json_array_get(files, 1);
    assert(csilk_json_array_size(csilk_json_get_array(f_py, "symbols")) >= 3);
    /* TS has Config, start */
    const csilk_json_t* f_ts = csilk_json_array_get(files, 2);
    assert(csilk_json_array_size(csilk_json_get_array(f_ts, "symbols")) >= 2);
    /* Markdown skips fenced '# not a heading' -> exactly 2 headings */
    const csilk_json_t* f_md = csilk_json_array_get(files, 3);
    assert(csilk_json_array_size(csilk_json_get_array(f_md, "symbols")) == 2);
    /* JSON has name, meta */
    const csilk_json_t* f_js = csilk_json_array_get(files, 4);
    assert(csilk_json_array_size(csilk_json_get_array(f_js, "symbols")) == 2);

    csilk_json_free(j_out);
    free(r_out);

    /* read_file multi-range slices */
    char* r_rg = call_tool(&ctx, "read_file",
                           "{\"path\":\"sample.c\",\"ranges\":[[12,14],[2,4]]}");
    csilk_json_t* j_rg = csilk_json_parse(r_rg);
    assert(j_rg != NULL);
    assert((int)db_get_int(j_rg, "ranges_returned") == 2);
    const char* content = csilk_json_get_string(j_rg, "content");
    assert(content != NULL);
    const char* h1 = strstr(content, "--- lines 2-4 ---");
    const char* h2 = strstr(content, "--- lines 12-14 ---");
    assert(h1 != NULL && h2 != NULL && h1 < h2);
    assert(strstr(content, "point_t") != NULL);
    assert(strstr(content, "main") != NULL);
    assert(strstr(content, "compute_sum(int") == NULL);
    csilk_json_free(j_rg);
    free(r_rg);

    /* read_file line-limit truncation exposes next_start_line for auto-continue */
    char    pl[512];
    snprintf(pl, sizeof(pl), "%s/lines.txt", ws);
    FILE* fl = fopen(pl, "wb");
    assert(fl != NULL);
    for (int i = 1; i <= 700; i++) {
        fprintf(fl, "line %d payload\n", i);
    }
    fclose(fl);

    char* r_ln = call_tool(&ctx, "read_file", "{\"path\":\"lines.txt\"}");
    csilk_json_t* j_ln = csilk_json_parse(r_ln);
    assert(j_ln != NULL);
    assert(csilk_json_as_bool(csilk_json_get(j_ln, "truncated"), false) == true);
    assert((int)db_get_int(j_ln, "total_lines") == 700);
    assert((int)db_get_int(j_ln, "next_start_line") == 601);

    /* Continuing from the hint yields the remaining lines, untruncated. */
    char* r_ln2 = call_tool(&ctx, "read_file", "{\"path\":\"lines.txt\",\"start_line\":601}");
    csilk_json_t* j_ln2 = csilk_json_parse(r_ln2);
    assert(j_ln2 != NULL);
    assert(csilk_json_as_bool(csilk_json_get(j_ln2, "truncated"), false) == false);
    assert((int)db_get_int(j_ln2, "start_line") == 601);
    assert((int)db_get_int(j_ln2, "end_line") == 700);
    assert(csilk_json_get(j_ln2, "next_start_line") == NULL);

    /* ranges byte-limit truncation also reports the resume point after the
     * last requested range end (6000 lines x 17 bytes > 64KB budget) */
    char    pl2[512];
    snprintf(pl2, sizeof(pl2), "%s/lines_big.txt", ws);
    FILE* fb = fopen(pl2, "wb");
    assert(fb != NULL);
    for (int i = 1; i <= 6000; i++) {
        fprintf(fb, "line %04d payload\n", i);
    }
    fclose(fb);

    char* r_rg2 = call_tool(&ctx, "read_file", "{\"path\":\"lines_big.txt\",\"ranges\":[[1,6000]]}");
    csilk_json_t* j_rg2 = csilk_json_parse(r_rg2);
    assert(j_rg2 != NULL);
    assert(csilk_json_as_bool(csilk_json_get(j_rg2, "truncated"), false) == true);
    /* Hint is the first line not emitted (after the 2000-line cap). */
    assert((int)db_get_int(j_rg2, "next_start_line") == 2001);
    csilk_json_free(j_rg2);
    free(r_rg2);

    csilk_json_free(j_ln2);
    free(r_ln2);
    csilk_json_free(j_ln);
    free(r_ln);

    printf("[PASS] test_p1a_file_outline_and_ranges\n");
}

static int64_t
now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

typedef struct {
    volatile bool* flag;
    int            delay_ms;
} cancel_trigger_arg_t;

static void*
cancel_trigger_thread(void* arg)
{
    cancel_trigger_arg_t* a = (cancel_trigger_arg_t*)arg;
    struct timespec ts = {
        .tv_sec = a->delay_ms / 1000,
        .tv_nsec = (long)(a->delay_ms % 1000) * 1000000L,
    };
    nanosleep(&ts, NULL);
    *a->flag = true;
    return NULL;
}

static void
test_p1b_run_checks(const char* ws)
{
    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_DANGER_FULL_ACCESS;

    assert(ai_tool_coding_is_coding_tool("run_checks"));
    assert(ai_permission_get_level("run_checks") == AI_PERM_WRITE);
    assert(ai_risk_assess("run_checks", NULL) == AI_RISK_HIGH);

    /* Concurrency check: 3 x sleep 0.25 with concurrency 3 should finish well under 650ms */
    int64_t t0 = now_ms();
    char* r_conc = call_tool(
        &ctx,
        "run_checks",
        "{\"concurrency\":3,\"commands\":["
        "{\"name\":\"s1\",\"command\":\"sleep 0.25 && echo OK1\"},"
        "{\"name\":\"s2\",\"command\":\"sleep 0.25 && echo OK2\"},"
        "{\"name\":\"s3\",\"command\":\"sleep 0.25 && echo OK3\"}"
        "]}");
    int64_t dt_conc = now_ms() - t0;
    csilk_json_t* j_conc = csilk_json_parse(r_conc);
    assert(j_conc != NULL);
    assert(csilk_json_as_bool(csilk_json_get(j_conc, "ok"), false) == true);
    assert((int)db_get_int(j_conc, "passed") == 3);
    assert((int)db_get_int(j_conc, "failed") == 0);
    assert(dt_conc < 700);
    /* Compact mode omits stdout for passing checks */
    const csilk_json_t* first_r = csilk_json_array_get(csilk_json_get_array(j_conc, "results"), 0);
    assert(csilk_json_get(first_r, "stdout") == NULL);
    csilk_json_free(j_conc);
    free(r_conc);

    /* Compact keeps failure details; full keeps passing stdout */
    char* r_cf = call_tool(
        &ctx,
        "run_checks",
        "{\"output_mode\":\"compact\",\"commands\":["
        "{\"name\":\"ok\",\"command\":\"echo PASS_OUT\"},"
        "{\"name\":\"bad\",\"command\":\"echo FAIL_ERR >&2; exit 2\"}"
        "]}");
    csilk_json_t* j_cf = csilk_json_parse(r_cf);
    assert(csilk_json_as_bool(csilk_json_get(j_cf, "ok"), true) == false);
    const csilk_json_t* res_arr = csilk_json_get_array(j_cf, "results");
    assert(csilk_json_get(csilk_json_array_get(res_arr, 0), "stdout") == NULL);
    const char* bad_err = csilk_json_get_string(csilk_json_array_get(res_arr, 1), "stderr");
    assert(bad_err != NULL && strstr(bad_err, "FAIL_ERR") != NULL);
    csilk_json_free(j_cf);
    free(r_cf);

    char* r_full = call_tool(
        &ctx,
        "run_checks",
        "{\"output_mode\":\"full\",\"commands\":[{\"name\":\"ok\",\"command\":\"echo FULL_OUT\"}]}");
    csilk_json_t* j_full = csilk_json_parse(r_full);
    const char* full_out =
        csilk_json_get_string(csilk_json_array_get(csilk_json_get_array(j_full, "results"), 0), "stdout");
    assert(full_out != NULL && strstr(full_out, "FULL_OUT") != NULL);
    csilk_json_free(j_full);
    free(r_full);

    /* Immediate cancellation */
    volatile bool cancel = false;
    ctx.cancel_token = &cancel;
    cancel_trigger_arg_t carg = {.flag = &cancel, .delay_ms = 120};
    pthread_t cth;
    assert(pthread_create(&cth, NULL, cancel_trigger_thread, &carg) == 0);
    int64_t tc0 = now_ms();
    char* r_can = call_tool(
        &ctx,
        "run_checks",
        "{\"commands\":[{\"name\":\"slow\",\"command\":\"sleep 10\"}]}");
    int64_t dt_can = now_ms() - tc0;
    pthread_join(cth, NULL);
    ctx.cancel_token = NULL;
    csilk_json_t* j_can = csilk_json_parse(r_can);
    assert(csilk_json_as_bool(csilk_json_get(j_can, "cancelled"), false) == true);
    assert(csilk_json_as_bool(csilk_json_get(j_can, "ok"), true) == false);
    assert(dt_can < 1000);
    csilk_json_free(j_can);
    free(r_can);

    /* ExecPolicy aggregation */
    coding_exec_policy_eval_t ev;
    csilk_json_t* a_ro = csilk_json_parse(
        "{\"commands\":[{\"command\":\"ls\"},{\"command\":\"pwd\"}]}");
    coding_exec_policy_evaluate(
        "run_checks", a_ro, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, NULL, &ev);
    assert(ev.is_safe_readonly && !ev.needs_approval);
    csilk_json_free(a_ro);

    csilk_json_t* a_mut = csilk_json_parse(
        "{\"commands\":[{\"command\":\"ls\"},{\"command\":\"touch foo\"}]}");
    coding_exec_policy_evaluate(
        "run_checks", a_mut, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, NULL, &ev);
    assert(!ev.is_safe_readonly && ev.needs_approval);
    csilk_json_free(a_mut);

    ai_exec_policy_rule_t rule = {0};
    snprintf(rule.prefix, sizeof(rule.prefix), "forbidden_cmd");
    rule.action = AI_EXEC_RULE_FORBID;
    snprintf(rule.justification, sizeof(rule.justification), "blocked by test");
    coding_exec_policy_set_rules(&rule, 1);
    csilk_json_t* a_forb = csilk_json_parse(
        "{\"commands\":[{\"command\":\"ls\"},{\"command\":\"forbidden_cmd arg\"}]}");
    coding_exec_policy_evaluate(
        "run_checks", a_forb, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_NEVER, NULL, &ev);
    assert(ev.matched_rule == AI_EXEC_RULE_FORBID && ev.needs_approval);
    csilk_json_free(a_forb);
    coding_exec_policy_set_rules(NULL, 0);

    printf("[PASS] test_p1b_run_checks (concurrency %lldms, cancel %lldms)\n",
           (long long)dt_conc,
           (long long)dt_can);
}

static void
test_p2a_apply_patch_verify_and_best_effort(const char* ws)
{
    char target[512], good_f[512], bad_f[512];
    snprintf(target, sizeof(target), "%s/edit.txt", ws);
    snprintf(good_f, sizeof(good_f), "%s/good.txt", ws);
    snprintf(bad_f, sizeof(bad_f), "%s/bad.txt", ws);
    write_text(target, "hello world\n");
    write_text(good_f, "old good\n");
    write_text(bad_f, "old bad\n");

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_DANGER_FULL_ACCESS;

    /* 1. Passing inline verify */
    char* r_ok = call_tool(
        &ctx,
        "apply_patch",
        "{\"path\":\"edit.txt\",\"old_text\":\"hello\",\"new_text\":\"hi\","
        "\"verify\":\"grep -q 'hi world' edit.txt && echo VERIFY_OK\"}");
    csilk_json_t* j_ok = csilk_json_parse(r_ok);
    assert(csilk_json_as_bool(csilk_json_get(j_ok, "ok"), false) == true);
    const csilk_json_t* v_ok = csilk_json_get_object(j_ok, "verify");
    assert(v_ok != NULL);
    assert(csilk_json_as_bool(csilk_json_get(v_ok, "ok"), false) == true);
    assert((int)db_get_int(v_ok, "exit_code") == 0);
    assert(strstr(csilk_json_get_string(v_ok, "stdout"), "VERIFY_OK") != NULL);
    csilk_json_free(j_ok);
    free(r_ok);

    /* 2. Failing inline verify keeps edit applied */
    char* r_vf = call_tool(
        &ctx,
        "apply_patch",
        "{\"path\":\"edit.txt\",\"old_text\":\"hi\",\"new_text\":\"hey\","
        "\"verify\":\"echo VERIFY_FAIL >&2; exit 3\"}");
    csilk_json_t* j_vf = csilk_json_parse(r_vf);
    assert(csilk_json_as_bool(csilk_json_get(j_vf, "ok"), false) == true);
    const csilk_json_t* v_vf = csilk_json_get_object(j_vf, "verify");
    assert(v_vf != NULL);
    assert(csilk_json_as_bool(csilk_json_get(v_vf, "ok"), true) == false);
    assert((int)db_get_int(v_vf, "exit_code") == 3);
    assert(csilk_json_get_string(v_vf, "summary") != NULL &&
           strstr(csilk_json_get_string(v_vf, "summary"), "FAIL") != NULL);
    csilk_json_free(j_vf);
    free(r_vf);

    /* 2b. Oversized passing verify compacts stdout to head+tail */
    char* r_big_ok = call_tool(
        &ctx,
        "apply_patch",
        "{\"path\":\"edit.txt\",\"old_text\":\"hey\",\"new_text\":\"yo\","
        "\"verify\":\"printf 'HEAD_MARK\\\\n'; i=0; while [ $i -lt 120 ]; do "
        "printf '0123456789abcdef\\\\n'; i=$((i+1)); done; printf 'TAIL_MARK\\\\n'\"}");
    csilk_json_t* j_big_ok = csilk_json_parse(r_big_ok);
    const csilk_json_t* v_big_ok = csilk_json_get_object(j_big_ok, "verify");
    assert(v_big_ok != NULL);
    assert(csilk_json_as_bool(csilk_json_get(v_big_ok, "ok"), false) == true);
    assert(csilk_json_as_bool(csilk_json_get(v_big_ok, "stdout_truncated"), false) == true);
    assert(csilk_json_get_string(v_big_ok, "summary") != NULL &&
           strstr(csilk_json_get_string(v_big_ok, "summary"), "PASS") != NULL);
    const char* big_out = csilk_json_get_string(v_big_ok, "stdout");
    assert(big_out && strstr(big_out, "HEAD_MARK") != NULL &&
           strstr(big_out, "TAIL_MARK") != NULL && strlen(big_out) < 1200);
    csilk_json_free(j_big_ok);
    free(r_big_ok);

    /* 3. dry_run skips verify */
    char* r_dr = call_tool(
        &ctx,
        "apply_patch",
        "{\"path\":\"edit.txt\",\"old_text\":\"yo\",\"new_text\":\"dry\","
        "\"dry_run\":true,\"verify\":\"exit 9\"}");
    csilk_json_t* j_dr = csilk_json_parse(r_dr);
    assert(csilk_json_as_bool(csilk_json_get(j_dr, "ok"), false) == true);
    assert(csilk_json_get(j_dr, "verify") == NULL);
    csilk_json_free(j_dr);
    free(r_dr);

    /* 4. Multi-file patch atomic rollback when best_effort=false */
    const char* mp =
        "*** Begin Patch\n"
        "*** Update File: good.txt\n"
        "@@\n"
        "-old good\n"
        "+new good\n"
        "*** Update File: bad.txt\n"
        "@@\n"
        "-nonexistent context\n"
        "+new bad\n"
        "*** End Patch\n";
    csilk_json_t* a_at = csilk_json_object();
    csilk_json_add_string(a_at, "patch", mp);
    char* r_at = ai_tool_find("apply_patch")->execute(ai_tool_find("apply_patch"), &ctx, a_at);
    csilk_json_t* j_at = csilk_json_parse(r_at);
    assert(csilk_json_get_string(j_at, "error") != NULL);
    csilk_json_free(j_at);
    free(r_at);
    csilk_json_free(a_at);

    /* Verify good.txt was NOT modified */
    FILE* gfp = fopen(good_f, "rb");
    char gbuf[64] = {0};
    assert(gfp != NULL);
    size_t gn = fread(gbuf, 1, sizeof(gbuf) - 1, gfp);
    fclose(gfp);
    gbuf[gn] = '\0';
    assert(strstr(gbuf, "old good") != NULL);

    /* 5. Multi-file patch with best_effort=true writes good.txt and reports failed_files */
    csilk_json_t* a_be = csilk_json_object();
    csilk_json_add_string(a_be, "patch", mp);
    csilk_json_add_bool(a_be, "best_effort", true);
    char* r_be = ai_tool_find("apply_patch")->execute(ai_tool_find("apply_patch"), &ctx, a_be);
    csilk_json_t* j_be = csilk_json_parse(r_be);
    assert(csilk_json_as_bool(csilk_json_get(j_be, "ok"), true) == false);
    assert(csilk_json_array_size(csilk_json_get_array(j_be, "applied_files")) == 1);
    assert(csilk_json_array_size(csilk_json_get_array(j_be, "failed_files")) == 1);
    csilk_json_free(j_be);
    free(r_be);
    csilk_json_free(a_be);

    gfp = fopen(good_f, "rb");
    memset(gbuf, 0, sizeof(gbuf));
    gn = fread(gbuf, 1, sizeof(gbuf) - 1, gfp);
    fclose(gfp);
    gbuf[gn] = '\0';
    assert(strstr(gbuf, "new good") != NULL);

    /* 6. ExecPolicy checks verify command even when apply_patch is cached */
    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    ai_approval_session_cache_add(&cache, "apply_patch");

    coding_exec_policy_eval_t ev;
    csilk_json_t* a_vp = csilk_json_parse("{\"path\":\"edit.txt\",\"verify\":\"touch side_effect\"}");
    coding_exec_policy_evaluate(
        "apply_patch", a_vp, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST, &cache, &ev);
    assert(ev.needs_approval && ev.prefix_key[0] == '\0');
    csilk_json_free(a_vp);

    ai_exec_policy_rule_t rule = {0};
    snprintf(rule.prefix, sizeof(rule.prefix), "evil_verify");
    rule.action = AI_EXEC_RULE_FORBID;
    coding_exec_policy_set_rules(&rule, 1);
    csilk_json_t* a_vf = csilk_json_parse("{\"path\":\"edit.txt\",\"verify\":\"evil_verify\"}");
    coding_exec_policy_evaluate(
        "apply_patch", a_vf, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_NEVER, &cache, &ev);
    assert(ev.matched_rule == AI_EXEC_RULE_FORBID && ev.needs_approval);
    csilk_json_free(a_vf);
    coding_exec_policy_set_rules(NULL, 0);

    printf("[PASS] test_p2a_apply_patch_verify_and_best_effort\n");
}

static void
test_p2b_subagent_discipline(const char* ws)
{
    coding_subagent_def_t def;
    assert(coding_subagent_find_def(ws, "explorer", &def));
    assert(strstr(def.tools, "file_outline") != NULL);

    assert(coding_subagent_find_def(ws, "reviewer", &def));
    assert(strstr(def.tools, "file_outline") != NULL);
    assert(strstr(def.tools, "run_checks") != NULL);

    printf("[PASS] test_p2b_subagent_discipline\n");
}

static bool
env_has_tool_name(const loop_exec_env_t* env, const char* name)
{
    for (size_t i = 0; i < env->tool_count; i++) {
        if (env->tools[i].function.name && strcmp(env->tools[i].function.name, name) == 0) {
            return true;
        }
    }
    return false;
}

static void
test_prompt_and_schema_token_efficiency(const char* ws)
{
    /* 1. Alias tools hidden from LLM schema but remain findable and coding-flagged */
    static const char* const k_aliases[] = {
        "shell_command", "shell_start", "shell_poll", "send_input", "wait",
    };
    size_t                 def_cnt = 0;
    const csilk_ai_tool_t* defs = ai_tool_get_coding_csilk_definitions(&def_cnt);
    assert(defs != NULL && def_cnt > 0);
    for (size_t a = 0; a < sizeof(k_aliases) / sizeof(k_aliases[0]); a++) {
        assert(ai_tool_find(k_aliases[a]) != NULL);
        assert(ai_tool_coding_is_coding_tool(k_aliases[a]));
        for (size_t i = 0; i < def_cnt; i++) {
            assert(strcmp(defs[i].function.name, k_aliases[a]) != 0);
        }
    }

    /* 2. Total serialized coding tool schema bytes stays under 18,000.
     * Budget history: 16,600 was set with 31 tools (fa13065, 2026-12-27);
     * report_finding (0ebbe1e, 2026-12-30) pushed the total to ~17.5KB across
     * 32 tools. The cap exists to catch runaway schema growth (each byte is
     * prompt tokens on every turn), not to pin an exact tool count — raise it
     * deliberately when adding tools, and keep the headroom honest. */
    size_t schema_bytes = 0;
    for (size_t i = 0; i < def_cnt; i++) {
        if (defs[i].function.name) {
            schema_bytes += strlen(defs[i].function.name);
        }
        if (defs[i].function.description) {
            schema_bytes += strlen(defs[i].function.description);
        }
        if (defs[i].function.parameters_json) {
            size_t slen = 0;
            char*  s = csilk_json_serialize(defs[i].function.parameters_json, &slen);
            assert(s != NULL);
            schema_bytes += slen;
            free(s);
        }
    }
    printf("[INFO] coding tool defs=%zu, total schema bytes=%zu\n", def_cnt, schema_bytes);
    assert(schema_bytes < 18000);

    /* 3. Workspace prompt caps git_status for repos with many untracked files */
    char git_ws[512];
    snprintf(git_ws, sizeof(git_ws), "%s/git_cap", ws);
    assert(mkdir(git_ws, 0755) == 0);
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "git -C '%s' init -q", git_ws);
    assert(system(cmd) == 0);
    for (int i = 0; i < 36; i++) {
        char fp[576];
        snprintf(fp, sizeof(fp), "%s/untracked_%02d.txt", git_ws, i);
        write_text(fp, "x\n");
    }
    char* wp = coding_build_workspace_prompt(git_ws, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST);
    assert(wp != NULL);
    assert(strstr(wp, "... (+") != NULL);
    printf("[INFO] capped workspace prompt bytes=%zu\n", strlen(wp));
    assert(strlen(wp) < 4300);
    free(wp);

    /* 4. Runtime loop_prepare_env pruning, skill gating & cache prefix ordering */
    char iso_home[512], cfg_path[512], sk_dir[576], sk_md[608];
    snprintf(iso_home, sizeof(iso_home), "%s/pico_home", ws);
    snprintf(cfg_path, sizeof(cfg_path), "%s/ai.json", ws);
    snprintf(sk_dir, sizeof(sk_dir), "%s/.agents/skills/demo", git_ws);
    snprintf(sk_md, sizeof(sk_md), "%s/SKILL.md", sk_dir);
    assert(mkdir(iso_home, 0700) == 0);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", sk_dir);
    assert(system(cmd) == 0);
    write_text(sk_md, "---\nname: demo\ndescription: Demo skill description\n---\nDemo instructions.\n");
    write_text(
        cfg_path,
        "{\"default_provider\":\"ollama\",\"default_model\":\"qwen\",\"system_prompt\":\"SYS_BASE\","
        "\"providers\":[{\"id\":\"ollama\",\"name\":\"Ollama\",\"driver\":\"ollama\","
        "\"base_url\":\"http://127.0.0.1:11434/v1\",\"models\":[\"qwen\"]}]}");

    const char* old_home_env = getenv("PICO_AGENT_HOME");
    char*       old_home = old_home_env ? strdup(old_home_env) : NULL;
    const char* old_cfg_env = getenv("AI_CONFIG");
    char*       old_cfg = old_cfg_env ? strdup(old_cfg_env) : NULL;
    setenv("PICO_AGENT_HOME", iso_home, 1);
    setenv("AI_CONFIG", cfg_path, 1);
    ai_config_provider_init(NULL);

    /* 4a. Main read-only session with web search: no MCP resource tools, no apply_patch, static blocks before <environment_context> */
    {
        ai_runtime_context_t rctx;
        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.enable_web_search = true;
        rctx.sandbox_mode = AI_SANDBOX_READ_ONLY;
        rctx.approval_policy = AI_APPROVAL_ON_REQUEST;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", git_ws);
        csilk_json_t* msgs = csilk_json_array();
        csilk_json_t* um = csilk_json_object();
        csilk_json_add_string(um, "role", "user");
        csilk_json_add_string(um, "content", "inspect repo");
        csilk_json_array_append(msgs, um);
        csilk_json_free(rctx.messages);
        rctx.messages = msgs;

        loop_exec_env_t     env;
        ai_runtime_status_t st = loop_prepare_env(&rctx, NULL, NULL, &env);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(!env_has_tool_name(&env, "list_mcp_resources"));
        assert(!env_has_tool_name(&env, "list_mcp_resource_templates"));
        assert(!env_has_tool_name(&env, "read_mcp_resource"));
        assert(!env_has_tool_name(&env, "apply_patch"));
        assert(env_has_tool_name(&env, "web_search"));
        assert(env.msgs[0].content != NULL);
        const char* p_sk = strstr(env.msgs[0].content, "[AVAILABLE LOCAL SKILLS]");
        const char* p_sa = strstr(env.msgs[0].content, "[AVAILABLE SUBAGENT ROLES]");
        const char* p_wb = strstr(env.msgs[0].content, "[WEB TOOLS]");
        const char* p_ec = strstr(env.msgs[0].content, "<environment_context>");
        assert(p_sk != NULL && p_sa != NULL && p_wb != NULL && p_ec != NULL);
        assert(p_sk < p_ec && p_sa < p_ec && p_wb < p_ec);
        printf("[INFO] full system prompt bytes=%zu\n", strlen(env.msgs[0].content));
        if (env.auto_created_trace && env.trace) {
            ai_trace_destroy(env.trace);
        }
        loop_cleanup_env(&env);
        ai_runtime_context_free(&rctx);
    }

    /* 4b. Subagent with restricted allowed_tools (no use_skill): skills L1 omitted */
    {
        ai_runtime_context_t rctx;
        ai_runtime_context_init(&rctx);
        rctx.user_id = 1;
        rctx.enable_coding_tools = true;
        rctx.subagent_depth = 1;
        rctx.sandbox_mode = AI_SANDBOX_READ_ONLY;
        rctx.approval_policy = AI_APPROVAL_NEVER;
        snprintf(rctx.workspace_root, sizeof(rctx.workspace_root), "%s", git_ws);
        snprintf(rctx.allowed_tools, sizeof(rctx.allowed_tools), "read_file,search_files");
        csilk_json_t* msgs = csilk_json_array();
        csilk_json_t* um = csilk_json_object();
        csilk_json_add_string(um, "role", "user");
        csilk_json_add_string(um, "content", "trace files");
        csilk_json_array_append(msgs, um);
        csilk_json_free(rctx.messages);
        rctx.messages = msgs;

        loop_exec_env_t     env;
        ai_runtime_status_t st = loop_prepare_env(&rctx, NULL, NULL, &env);
        assert(st.code == AI_RUNTIME_ERR_OK);
        assert(env_has_tool_name(&env, "read_file"));
        assert(env_has_tool_name(&env, "search_files"));
        assert(!env_has_tool_name(&env, "use_skill"));
        assert(env.msgs[0].content != NULL);
        assert(strstr(env.msgs[0].content, "[AVAILABLE LOCAL SKILLS]") == NULL);
        if (env.auto_created_trace && env.trace) {
            ai_trace_destroy(env.trace);
        }
        loop_cleanup_env(&env);
        ai_runtime_context_free(&rctx);
    }

    ai_config_provider_shutdown();
    if (old_home) {
        setenv("PICO_AGENT_HOME", old_home, 1);
        free(old_home);
    } else {
        unsetenv("PICO_AGENT_HOME");
    }
    if (old_cfg) {
        setenv("AI_CONFIG", old_cfg, 1);
        free(old_cfg);
    } else {
        unsetenv("AI_CONFIG");
    }

    printf("[PASS] test_prompt_and_schema_token_efficiency\n");
}

static void
test_output_sanitizer_failure_aware(void)
{
    /* Build a synthetic failing build log: many progress lines + warning block
     * BEFORE the first error, then a verbatim error tail that must survive. */
    char* log = (char*)malloc(64 * 1024);
    assert(log != NULL);
    size_t off = 0;
    for (int i = 0; i < 40; i++) {
        off += (size_t)snprintf(log + off, 64 * 1024 - off, "[ %2d%%] Building C object src/f%d.c.o\n", i * 2, i);
    }
    off += (size_t)snprintf(log + off, 64 * 1024 - off,
                            "src/a.c:10:1: warning: unused variable 'x'\n"
                            "src/a.c:10:1: note: declared here\n"
                            "   | ^\n"
                            "src/b.c:20:1: warning: unused parameter 'y'\n"
                            "src/b.c:20:1: note: declared here\n"
                            "   | ^\n");
    const char* err_tail =
        "src/main.c:42:5: error: expected ';' before '}'\n"
        "   42 |     return 0\n"
        "      |         ^\n"
        "compilation terminated due to -Wfatal-errors.\n";
    off += (size_t)snprintf(log + off, 64 * 1024 - off, "%s", err_tail);

    size_t out_len = 0;
    char*  out = coding_output_sanitize_failure(log, off, 4096, true, "abc123def4567890", &out_len);
    assert(out != NULL);
    /* The verbatim error tail must be preserved 100%. */
    assert(strstr(out, "error: expected ';' before '}'") != NULL);
    assert(strstr(out, "compilation terminated due to -Wfatal-errors.") != NULL);
    /* The artifact recall hint must point at the stored full log. */
    assert(strstr(out, "abc123def4567890") != NULL);
    /* Progress noise before the failure must be folded (banner present). */
    assert(strstr(out, "omitted before first failure") != NULL);
    free(out);

    /* Success path: no error marker -> generic sanitizer, no fold banner. */
    char* ok_log = (char*)malloc(64 * 1024);
    assert(ok_log != NULL);
    size_t ok_off = 0;
    for (int i = 0; i < 40; i++) {
        ok_off += (size_t)snprintf(ok_log + ok_off, 64 * 1024 - ok_off,
                                   "[ %2d%%] Built target lib%d\n", i * 2, i);
    }
    ok_off += (size_t)snprintf(ok_log + ok_off, 64 * 1024 - ok_off, "[100%%] Built target app\nDone.\n");
    size_t ok_len = 0;
    char*  ok_out = coding_output_sanitize_failure(ok_log, ok_off, 4096, false, NULL, &ok_len);
    assert(ok_out != NULL);
    assert(strstr(ok_out, "omitted before first failure") == NULL);
    free(ok_out);

    free(log);
    free(ok_log);
    printf("[PASS] output sanitizer (failure-aware fold + verbatim error tail)\n");
}

static void
test_read_file_batch(const char* ws)
{
    char f1[512], f2[512], fbig[512];
    snprintf(f1, sizeof(f1), "%s/b1.txt", ws);
    snprintf(f2, sizeof(f2), "%s/b2.txt", ws);
    snprintf(fbig, sizeof(fbig), "%s/bbig.txt", ws);
    write_text(f1, "alpha1\nalpha2\nalpha3\n");
    write_text(f2, "beta1\nbeta2\n");

    char* big = (char*)malloc(30000);
    assert(big != NULL);
    memset(big, 'x', 29998);
    for (int i = 99; i < 29998; i += 100) {
        big[i] = '\n';
    }
    big[29998] = '\n';
    big[29999] = '\0';
    write_text(fbig, big);
    free(big);

    ai_tool_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.workspace_root, sizeof(ctx.workspace_root), "%s", ws);
    ctx.sandbox_mode = AI_SANDBOX_READ_ONLY;

    /* 1. Multi-file batch read with best-effort missing & traversal errors */
    char* r = call_tool(
        &ctx,
        "read_file",
        "{\"paths\":[\"b1.txt\",\"b2.txt\",\"missing.txt\",\"../etc/passwd\"],\"limit\":2}");
    csilk_json_t* j = csilk_json_parse(r);
    assert(j != NULL);
    assert(strcmp(csilk_json_get_string(j, "mode"), "batch") == 0);
    assert((int)db_get_int(j, "file_count") == 4);
    assert(csilk_json_as_bool(csilk_json_get(j, "truncated"), false) == true);
    const csilk_json_t* files = csilk_json_get_array(j, "files");
    assert(files && csilk_json_array_size(files) == 4);

    const csilk_json_t* e0 = csilk_json_array_get(files, 0);
    assert(strcmp(csilk_json_get_string(e0, "path"), "b1.txt") == 0);
    assert(csilk_json_as_bool(csilk_json_get(e0, "truncated"), false) == true);
    assert((int)db_get_int(e0, "next_start_line") == 3);
    assert(strstr(csilk_json_get_string(e0, "content"), "1: alpha1") != NULL);
    assert(strstr(csilk_json_get_string(e0, "content"), "alpha3") == NULL);

    const csilk_json_t* e1 = csilk_json_array_get(files, 1);
    assert(strcmp(csilk_json_get_string(e1, "path"), "b2.txt") == 0);
    assert(csilk_json_as_bool(csilk_json_get(e1, "truncated"), true) == false);
    assert(strstr(csilk_json_get_string(e1, "content"), "2: beta2") != NULL);

    const csilk_json_t* e2 = csilk_json_array_get(files, 2);
    assert(csilk_json_get_string(e2, "error") != NULL);
    const csilk_json_t* e3 = csilk_json_array_get(files, 3);
    assert(csilk_json_get_string(e3, "error") != NULL);
    csilk_json_free(j);
    free(r);

    /* 2. Batch byte budget truncates oversized reads cleanly */
    char* r2 = call_tool(&ctx, "read_file", "{\"paths\":[\"bbig.txt\",\"b1.txt\"]}");
    csilk_json_t* j2 = csilk_json_parse(r2);
    assert(j2 != NULL);
    assert(csilk_json_as_bool(csilk_json_get(j2, "truncated"), false) == true);
    const csilk_json_t* files2 = csilk_json_get_array(j2, "files");
    assert(files2 && csilk_json_array_size(files2) == 2);
    assert(csilk_json_as_bool(csilk_json_get(csilk_json_array_get(files2, 0), "truncated"), false) == true);
    assert(strlen(csilk_json_get_string(csilk_json_array_get(files2, 0), "content")) <= 21000);
    assert(csilk_json_as_bool(csilk_json_get(csilk_json_array_get(files2, 1), "truncated"), false) == true);
    csilk_json_free(j2);
    free(r2);

    /* 3. Single-element paths + ranges falls through to range reader */
    char* r3 = call_tool(&ctx, "read_file", "{\"paths\":[\"b1.txt\"],\"ranges\":[[2,3]]}");
    csilk_json_t* j3 = csilk_json_parse(r3);
    assert(j3 != NULL);
    assert(strcmp(csilk_json_get_string(j3, "mode"), "ranges") == 0);
    assert(strstr(csilk_json_get_string(j3, "content"), "2: alpha2") != NULL);
    csilk_json_free(j3);
    free(r3);

    printf("[PASS] test_read_file_batch\n");
}

int
main(void)
{
    ai_tool_registry_init();

    char tmpl[] = "/tmp/pico-fast-tools-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    /* Isolate PICO_AGENT_HOME before any test runs so host ~/.pico-agent or ~/.codex AGENTS.md
     * cannot leak into workspace prompt size assertions. */
    const char* prev_home_env = getenv("PICO_AGENT_HOME");
    char*       prev_home = prev_home_env ? strdup(prev_home_env) : NULL;
    char        top_home[512];
    snprintf(top_home, sizeof(top_home), "%s/isolated_home", ws);
    assert(mkdir(top_home, 0700) == 0);
    setenv("PICO_AGENT_HOME", top_home, 1);

    test_p0_update_plan_parallel();
    test_p0_search_modes_and_spill(ws);
    test_p0_search_context_lines(ws);
    test_p0_search_paths_array(ws);
    test_p0_search_spill_budget_clamp();
    test_p0_search_multiline_span(ws);
    test_p0_shell_parallel_dispatch(ws);
    test_p0_prompt_hygiene(ws);
    test_p1a_file_outline_and_ranges(ws);
    test_read_file_batch(ws);
    test_p1b_run_checks(ws);
    test_p2a_apply_patch_verify_and_best_effort(ws);
    test_p2b_subagent_discipline(ws);
    test_prompt_and_schema_token_efficiency(ws);
    test_output_sanitizer_failure_aware();

    if (prev_home) {
        setenv("PICO_AGENT_HOME", prev_home, 1);
        free(prev_home);
    } else {
        unsetenv("PICO_AGENT_HOME");
    }

    char rm_cmd[512];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", ws);
    int rc = system(rm_cmd);
    (void)rc;
    printf("ALL fast tools tests PASSED.\n");
    return 0;
}
