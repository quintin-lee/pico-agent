/**
 * @file test_ai_review_units.c
 * @brief Unit tests for structured review findings, diff annotation, impact
 *        plan rendering and review prompt construction.
 */
#include "csilk/csilk.h"
#include "services/ai/coding/review/coding_review_findings.h"
#include "services/ai/coding/review/coding_review_impact_plan.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_tool_registration_and_validation(void)
{
    ai_tool_registry_init();
    const ai_tool_t* tool = ai_tool_find("report_finding");
    assert(tool != NULL);
    assert(tool->is_coding_tool);
    assert(!tool->is_mutation);
    assert(!tool->internal_only);
    assert(!tool->alias_only);
    assert(tool->risk == AI_RISK_READ_ONLY);
    assert(tool->permission == AI_PERM_READ);
    assert(tool->parameters_schema != NULL);

    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 0, "trace-review");
    assert(ctx != NULL);
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "/tmp");
    ctx->sandbox_mode = AI_SANDBOX_READ_ONLY;
    ctx->approval_policy = AI_APPROVAL_NEVER;
    coding_review_findings_clear();
    assert(coding_review_findings_count() == 0);

    const char* valid =
        "{\"title\":\"Missing null check\", \"body\":\"ctx may be NULL\", "
        "\"priority\":\"p1\", \"confidence\":0.85, \"file_path\":\"src/a.c\", "
        "\"line_start\":12, \"line_end\":10, \"suggestion\":\"check ctx\", "
        "\"suggested_code\":\"if (!ctx) return;\"}";
    char* res = ai_tool_dispatch(ctx, "report_finding", valid);
    assert(res != NULL);
    assert(strstr(res, "\"ok\":true") != NULL || strstr(res, "\"ok\": true") != NULL);
    assert(strstr(res, "P1") != NULL);
    assert(strstr(res, "src/a.c") != NULL);
    free(res);

    assert(coding_review_findings_count() == 1);
    char* snap = coding_review_findings_snapshot_json();
    assert(snap != NULL);
    assert(strstr(snap, "\"priority\":\"P1\"") != NULL);
    assert(strstr(snap, "\"line_start\":12") != NULL);
    assert(strstr(snap, "\"line_end\":12") != NULL);
    assert(strstr(snap, "\"confidence\":0.85") != NULL);
    assert(strstr(snap, "Missing null check") != NULL);
    assert(strstr(snap, "if (!ctx) return;") != NULL);
    free(snap);

    /* Priority normalization to uppercase and line_end validation. */
    const char* valid2 =
        "{\"title\":\"Second\", \"body\":\"details\", \"priority\":\"P0\", "
        "\"confidence\":1, \"file_path\":\"src/b.c\", \"line_start\":4, "
        "\"suggestion\":\"fix\"}";
    res = ai_tool_dispatch(ctx, "report_finding", valid2);
    assert(res != NULL && strstr(res, "P0") != NULL);
    free(res);
    assert(coding_review_findings_count() == 2);

    /* Invalid inputs must be rejected and must not be recorded. */
    const char* bad_inputs[] = {
        "{\"title\":\"\", \"body\":\"x\", \"priority\":\"P1\", \"confidence\":0.5, "
        "\"file_path\":\"a.c\", \"line_start\":1, \"suggestion\":\"s\"}",
        "{\"title\":\"x\", \"body\":\"  \", \"priority\":\"P1\", \"confidence\":0.5, "
        "\"file_path\":\"a.c\", \"line_start\":1, \"suggestion\":\"s\"}",
        "{\"title\":\"x\", \"body\":\"y\", \"priority\":\"P9\", \"confidence\":0.5, "
        "\"file_path\":\"a.c\", \"line_start\":1, \"suggestion\":\"s\"}",
        "{\"title\":\"x\", \"body\":\"y\", \"priority\":\"P1\", \"confidence\":1.5, "
        "\"file_path\":\"a.c\", \"line_start\":1, \"suggestion\":\"s\"}",
        "{\"title\":\"x\", \"body\":\"y\", \"priority\":\"P1\", \"confidence\":0.5, "
        "\"file_path\":\"\", \"line_start\":1, \"suggestion\":\"s\"}",
    };
    for (size_t i = 0; i < sizeof(bad_inputs) / sizeof(bad_inputs[0]); i++) {
        res = ai_tool_dispatch(ctx, "report_finding", bad_inputs[i]);
        assert(res != NULL);
        assert(strstr(res, "\"error\"") != NULL);
        free(res);
        assert(coding_review_findings_count() == 2);
    }

    char* md = coding_review_findings_format_markdown();
    assert(md != NULL);
    assert(strstr(md, "P1") != NULL && strstr(md, "Missing null check") != NULL);
    assert(strstr(md, "src/a.c:12") != NULL);
    assert(strstr(md, "if (!ctx) return;") != NULL);
    assert(strstr(md, "P0") != NULL && strstr(md, "Second") != NULL);
    free(md);

    coding_review_findings_clear();
    assert(coding_review_findings_count() == 0);
    md = coding_review_findings_format_markdown();
    assert(md != NULL && md[0] == '\0');
    free(md);

    ai_tool_context_free(ctx);
    printf("[PASS] report_finding registration, validation and accumulation\n");
}

static void
test_subagent_reviewer_tools(void)
{
    coding_subagent_def_t def;
    memset(&def, 0, sizeof(def));
    assert(coding_subagent_find_def(NULL, "reviewer", &def));
    assert(strstr(def.tools, "report_finding") != NULL);
    printf("[PASS] reviewer subagent exposes report_finding\n");
}

static void
test_diff_annotation(void)
{
    const char* diff =
        "diff --git a/a.c b/a.c\n"
        "--- a/a.c\n"
        "+++ b/a.c\n"
        "@@ -10,3 +20,4 @@ static void foo(void)\n"
        " ctx\n"
        "-old\n"
        "+new1\n"
        "+new2\n"
        "@@ -50,2 +60,2 @@\n"
        " keep\n"
        "-gone\n"
        "+added\\ No newline at end of file\n";
    /* Note: the added line above is literally "+added\\ No newline..." to test
     * backslash passthrough in a separate hunk below. */
    const char* diff2 =
        "diff --git a/a.c b/a.c\n"
        "--- a/a.c\n"
        "+++ b/a.c\n"
        "@@ -10,3 +20,4 @@\n"
        " ctx\n"
        "-old\n"
        "+new1\n"
        "+new2\n"
        "@@ -50,2 +60,2 @@\n"
        " keep\n"
        "-gone\n"
        "+added\n"
        "\\ No newline at end of file\n";
    char* out = coding_review_annotate_diff(diff2);
    assert(out != NULL);
    assert(strstr(out, "diff --git a/a.c b/a.c\n") != NULL);
    assert(strstr(out, "--- a/a.c\n") != NULL);
    assert(strstr(out, "+++ b/a.c\n") != NULL);
    assert(strstr(out, "20:  ctx\n") != NULL);
    assert(strstr(out, "11: -old\n") != NULL || strstr(out, "11: old\n") != NULL);
    assert(strstr(out, "21: +new1\n") != NULL || strstr(out, "21: new1\n") != NULL);
    assert(strstr(out, "22: +new2\n") != NULL || strstr(out, "22: new2\n") != NULL);
    assert(strstr(out, "60:  keep\n") != NULL);
    assert(strstr(out, "\\ No newline at end of file") != NULL);
    assert(out[strlen(out) - 1] == '\n');
    free(out);

    /* Trailing newline preservation for no-newline input. */
    char* no_nl = coding_review_annotate_diff("diff --git a/x b/x\n");
    assert(no_nl != NULL && no_nl[strlen(no_nl) - 1] == '\n');
    free(no_nl);
    (void)diff;
    printf("[PASS] diff line-number annotation resets hunks and preserves metadata\n");
}

static void
test_impact_plan(void)
{
    const char* diff =
        "diff --git a/src/runtime.c b/src/runtime.c\n"
        "--- a/src/runtime.c\n"
        "+++ b/src/runtime.c\n"
        "@@ -10,2 +10,3 @@ static void runner_step(void)\n"
        " \tvoid finish_turn(TurnContext* c) {\n"
        "-\tgoal_update(c, old);\n"
        "+\tfinish_turn(c);\n"
        "+\tgoal_update(c);\n"
        "@@ -30,2 +31,2 @@ int helper_fn(void)\n"
        "-\treturn old_call();\n"
        "+\treturn new_call();\n"
        "diff --git a/Cargo.lock b/Cargo.lock\n"
        "--- a/Cargo.lock\n"
        "+++ b/Cargo.lock\n"
        "@@ -1,1 +1,1 @@\n"
        "-oldpkg\n"
        "+newpkg\n";
    char* plan = coding_review_render_impact_plan(diff);
    assert(plan != NULL);
    assert(strstr(plan, "## Review impact plan (deterministic, code-graph guided)") != NULL);
    assert(strstr(plan, "- Changed files:") != NULL);
    assert(strstr(plan, "src/runtime.c") != NULL);
    assert(strstr(plan, "Cargo.lock") != NULL);
    assert(strstr(plan, "Lifecycle contract checks:") != NULL);
    assert(strstr(plan, "follow-up update") != NULL);
    assert(strstr(plan, "state/lifecycle") != NULL);
    assert(strstr(plan, "High-risk review targets") != NULL);
    assert(strstr(plan, "finish_turn") != NULL || strstr(plan, "GoalUpdate") != NULL ||
           strstr(plan, "TurnComplete") != NULL);
    assert(strstr(plan, "read_file") != NULL);
    assert(strstr(plan, "lsp_query") != NULL || strstr(plan, "file_outline") != NULL);
    free(plan);

    const char* lock_only =
        "diff --git a/web/package-lock.json b/web/package-lock.json\n"
        "--- a/web/package-lock.json\n"
        "+++ b/web/package-lock.json\n"
        "@@ -1,1 +1,1 @@\n"
        "-a\n"
        "+b\n";
    char* low = coding_review_render_impact_plan(lock_only);
    assert(low != NULL);
    assert(strstr(low, "No high-risk symbol targets were inferred") != NULL);
    assert(strstr(low, "code_explore") == NULL);
    free(low);

    char* empty = coding_review_render_impact_plan("");
    assert(empty != NULL);
    assert(strstr(empty, "none parsed from the diff") != NULL);
    assert(strstr(empty, "No high-risk symbol targets were inferred") != NULL);
    free(empty);
    printf("[PASS] impact plan changed-file filtering, lifecycle targets and checks\n");
}

static void
test_review_prompt(void)
{
    const char* diff =
        "diff --git a/src/a.c b/src/a.c\n"
        "--- a/src/a.c\n"
        "+++ b/src/a.c\n"
        "@@ -1,2 +1,2 @@ static int alpha(void)\n"
        "-\treturn 1;\n"
        "+\treturn 2;\n";
    char* prompt = coding_review_build_prompt(diff, "Fix title", "extra note", 4096);
    assert(prompt != NULL);
    assert(strstr(prompt, "Code review") != NULL);
    assert(strstr(prompt, "Do NOT modify files") != NULL);
    assert(strstr(prompt, "report_finding") != NULL);
    assert(strstr(prompt, "Changed files to review") != NULL);
    assert(strstr(prompt, "src/a.c") != NULL);
    assert(strstr(prompt, "Review impact plan") != NULL);
    assert(strstr(prompt, "1: -") != NULL || strstr(prompt, "1: \treturn") != NULL);
    assert(strstr(prompt, "Fix title") != NULL && strstr(prompt, "extra note") != NULL);
    assert(strstr(prompt, "```diff") != NULL);
    free(prompt);

    /* Truncation must note the cutoff. */
    size_t big_len = 9000;
    char* big = (char*)malloc(big_len + 1);
    assert(big != NULL);
    memset(big, 'x', big_len);
    big[big_len] = '\0';
    char* truncated = coding_review_build_prompt(big, NULL, NULL, 256);
    assert(truncated != NULL);
    assert(strstr(truncated, "diff truncated") != NULL);
    free(truncated);
    free(big);
    printf("[PASS] review prompt includes checklist, impact plan and annotated diff\n");
}

int
main(void)
{
    test_tool_registration_and_validation();
    test_subagent_reviewer_tools();
    test_diff_annotation();
    test_impact_plan();
    test_review_prompt();
    printf("ALL review unit tests PASSED\n");
    return 0;
}
