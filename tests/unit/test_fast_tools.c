#include "services/ai/coding/coding_context.h"
#include "services/ai/coding/coding_sandbox.h"
#include "services/ai/coding/coding_tools.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/risk.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "common/db.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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
test_p0_prompt_hygiene(const char* ws)
{
    char* prompt = coding_build_workspace_prompt(ws, AI_SANDBOX_WORKSPACE_WRITE, AI_APPROVAL_ON_REQUEST);
    assert(prompt != NULL);
    assert(strstr(prompt, "file_outline") != NULL);
    assert(strstr(prompt, "spill_path") != NULL);
    assert(strstr(prompt, "never spend a turn calling `update_plan` alone") != NULL);
    assert(strstr(prompt, "output_mode") != NULL);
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

    printf("[PASS] test_p1a_file_outline_and_ranges\n");
}

int
main(void)
{
    ai_tool_registry_init();
    ai_tool_coding_register_all();

    char tmpl[] = "/tmp/pico-fast-tools-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    test_p0_update_plan_parallel();
    test_p0_search_modes_and_spill(ws);
    test_p0_prompt_hygiene(ws);
    test_p1a_file_outline_and_ranges(ws);

    char rm_cmd[512];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", ws);
    int rc = system(rm_cmd);
    (void)rc;
    printf("ALL fast tools tests PASSED.\n");
    return 0;
}
