/**
 * @file test_subagent_pure_units.c
 * @brief Direct unit tests for the pure parsing/routing pieces of the
 *        subagent suite: the CSV fan-out table parser and template renderer
 *        (coding_tools_csv_agents_parse.c) and the automatic routing
 *        decision function (coding_subagent_routing.c). Routing decides
 *        whether work is delegated to a subagent and with which sandbox
 *        mode, so its guard rails (opt-out, depth limits, write-capability
 *        clamping) are safety-relevant.
 */
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/tools/coding_tools_csv_agents_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* CSV fan-out table parser                                             */
/* ------------------------------------------------------------------ */

static void
test_csv_basic_parse(void)
{
    coding_tools_csv_agents_priv_table_t tbl;
    const char* text = "name,task\nalpha,\"do the first thing\"\nbeta,plain value\n";
    assert(coding_tools_csv_agents_priv_parse_text(text, &tbl, 64) == 0);
    assert(tbl.col_count == 2);
    assert(tbl.row_count == 2);
    assert(strcmp(tbl.headers[0], "name") == 0);
    assert(strcmp(tbl.headers[1], "task") == 0);
    assert(strcmp(tbl.rows[0][0], "alpha") == 0);
    assert(strcmp(tbl.rows[0][1], "do the first thing") == 0);
    assert(strcmp(tbl.rows[1][1], "plain value") == 0);
    coding_tools_csv_agents_priv_table_free(&tbl);
}

static void
test_csv_quoted_and_escaped(void)
{
    coding_tools_csv_agents_priv_table_t tbl;
    /* Quoted field containing a comma, an embedded quote ("" escape), and
     * CRLF line endings. */
    const char* text = "a,b\r\n\"x,y\",\"he said \"\"hi\"\"\"\r\n";
    assert(coding_tools_csv_agents_priv_parse_text(text, &tbl, 64) == 0);
    assert(tbl.row_count == 1);
    assert(strcmp(tbl.rows[0][0], "x,y") == 0);
    assert(strcmp(tbl.rows[0][1], "he said \"hi\"") == 0);
    coding_tools_csv_agents_priv_table_free(&tbl);
}

static void
test_csv_bom_and_short_rows(void)
{
    coding_tools_csv_agents_priv_table_t tbl;
    /* UTF-8 BOM must be skipped, not parsed into the first header. */
    const char* text = "\xEF\xBB\xBFn,t\nv1,v2\n";
    assert(coding_tools_csv_agents_priv_parse_text(text, &tbl, 64) == 0);
    assert(strcmp(tbl.headers[0], "n") == 0);
    coding_tools_csv_agents_priv_table_free(&tbl);

    /* Short rows are padded with empty strings up to col_count. */
    const char* ragged = "a,b,c\n1,2\n";
    assert(coding_tools_csv_agents_priv_parse_text(ragged, &tbl, 64) == 0);
    assert(tbl.row_count == 1);
    assert(strcmp(tbl.rows[0][2], "") == 0);
    coding_tools_csv_agents_priv_table_free(&tbl);
}

static void
test_csv_invalid_inputs(void)
{
    coding_tools_csv_agents_priv_table_t tbl;
    assert(coding_tools_csv_agents_priv_parse_text(NULL, &tbl, 64) == -1);
    assert(coding_tools_csv_agents_priv_parse_text("", &tbl, 64) == -1);
}

static void
test_csv_template_render(void)
{
    coding_tools_csv_agents_priv_table_t tbl;
    const char* text = "role,prompt\nexplorer,summarize the repo\nworker,fix the bug\n";
    assert(coding_tools_csv_agents_priv_parse_text(text, &tbl, 64) == 0);

    char* out = coding_tools_csv_agents_priv_render_template(
        "delegate to {role}: {prompt}", &tbl, 0);
    assert(out != NULL);
    assert(strcmp(out, "delegate to explorer: summarize the repo") == 0);
    free(out);

    out = coding_tools_csv_agents_priv_render_template("[{role}]", &tbl, 1);
    assert(out != NULL);
    assert(strcmp(out, "[worker]") == 0);
    free(out);

    /* Unknown placeholders are kept verbatim (no column match). */
    out = coding_tools_csv_agents_priv_render_template("{missing}-{role}", &tbl, 0);
    assert(out != NULL);
    assert(strcmp(out, "{missing}-explorer") == 0);
    free(out);
    coding_tools_csv_agents_priv_table_free(&tbl);
}

/* ------------------------------------------------------------------ */
/* Automatic routing guard rails                                        */
/* ------------------------------------------------------------------ */

static coding_subagent_route_input_t
base_input(const char* prompt)
{
    coding_subagent_route_input_t in;
    memset(&in, 0, sizeof(in));
    in.workspace_root = NULL; /* no custom defs: builtin-only scoring */
    in.user_prompt = prompt;
    in.parent_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    in.parent_approval = AI_APPROVAL_NEVER; /* write-capable */
    in.auto_mode = CODING_SUBAGENT_AUTO_BALANCED;
    return in;
}

static void
test_route_empty_prompt_direct(void)
{
    coding_subagent_route_t route;
    coding_subagent_route_input_t in = base_input("");
    coding_subagent_route_task(&in, &route);
    assert(!route.should_delegate);
    assert(route.strategy == CODING_SUBAGENT_STRATEGY_DIRECT);
    assert(strstr(route.reason, "empty prompt") != NULL);

    /* NULL input is safe too. */
    coding_subagent_route_task(NULL, &route);
    assert(!route.should_delegate);
}

static void
test_route_auto_off_and_depth_guard(void)
{
    coding_subagent_route_t route;
    coding_subagent_route_input_t in = base_input(
        "review the diff and summarize all the changes across the repo");
    in.auto_mode = CODING_SUBAGENT_AUTO_OFF;
    coding_subagent_route_task(&in, &route);
    assert(!route.should_delegate);
    assert(strstr(route.reason, "auto_mode is off") != NULL);

    /* Nested subagents never spawn further subagents. */
    in = base_input("review the diff and summarize all the changes");
    in.subagent_depth = 1;
    coding_subagent_route_task(&in, &route);
    assert(!route.should_delegate);
    assert(strstr(route.reason, "nested subagent depth") != NULL);
}

static void
test_route_opt_out(void)
{
    coding_subagent_route_t route;
    coding_subagent_route_input_t in = base_input(
        "do not delegate, handle this review of the diff yourself please");
    coding_subagent_route_task(&in, &route);
    assert(!route.should_delegate);
    assert(strstr(route.reason, "opt-out") != NULL ||
           strstr(route.reason, "direct") != NULL);
}

static void
test_route_write_capability_clamping(void)
{
    coding_subagent_route_t route;
    /* Read-only parent + on-request approval: never write-capable, so a
     * worker role must not be recommended with workspace-write. */
    coding_subagent_route_input_t in = base_input(
        "implement the feature and write the tests for it now");
    in.parent_sandbox = AI_SANDBOX_READ_ONLY;
    in.parent_approval = AI_APPROVAL_ON_REQUEST;
    coding_subagent_route_task(&in, &route);
    assert(!route.write_capable);
    if (route.should_delegate) {
        assert(route.recommended_mode == AI_SANDBOX_READ_ONLY);
    }
}

static void
test_route_explorer_on_broad_scope(void)
{
    coding_subagent_route_t route;
    /* A long, broad exploration prompt should route to explorer (builtin). */
    coding_subagent_route_input_t in = base_input(
        "explore the whole repository and explain how the codebase is organized, "
        "including the build system, the test layout and every major module");
    coding_subagent_route_task(&in, &route);
    if (route.should_delegate) {
        assert(strcmp(route.recommended_role, "explorer") == 0);
        assert(route.recommended_mode == AI_SANDBOX_READ_ONLY);
        assert(route.confidence >= 25);
    }
    /* Whatever the decision, the reason must be populated. */
    assert(route.reason[0] != '\0');
}

static void
test_route_short_prompt_stays_direct(void)
{
    coding_subagent_route_t route;
    coding_subagent_route_input_t in = base_input("hi");
    coding_subagent_route_task(&in, &route);
    assert(!route.should_delegate);
}

static void
test_infer_role_defaults(void)
{
    char role[64] = {0};
    /* Empty task: default role, false result. */
    assert(!coding_subagent_infer_role(NULL, "", AI_SANDBOX_WORKSPACE_WRITE,
                                       AI_APPROVAL_NEVER, role, sizeof(role)));
    assert(strcmp(role, "default") == 0);
    /* NULL output buffer: safe false. */
    assert(!coding_subagent_infer_role(NULL, "task", AI_SANDBOX_READ_ONLY,
                                       AI_APPROVAL_ON_REQUEST, NULL, 0));
    /* A review-flavored prompt infers a non-default role or stays default
     * without crashing. */
    bool got = coding_subagent_infer_role(
        NULL, "review the diff of the latest commit and comment on the changes",
        AI_SANDBOX_READ_ONLY, AI_APPROVAL_ON_REQUEST, role, sizeof(role));
    (void)got;
    assert(role[0] != '\0');
}

int
main(void)
{
    test_csv_basic_parse();
    test_csv_quoted_and_escaped();
    test_csv_bom_and_short_rows();
    test_csv_invalid_inputs();
    test_csv_template_render();
    test_route_empty_prompt_direct();
    test_route_auto_off_and_depth_guard();
    test_route_opt_out();
    test_route_write_capability_clamping();
    test_route_explorer_on_broad_scope();
    test_route_short_prompt_stays_direct();
    test_infer_role_defaults();
    printf("PASS test_subagent_pure_units\n");
    return 0;
}