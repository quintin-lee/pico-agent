/**
 * @file test_ai_workflow_units.c
 * @brief Direct unit tests for workflow context state and workflow engine registry/definitions.
 */
#include "services/ai/workflow/context.h"
#include "services/ai/workflow/engine.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_workflow_context(void)
{
    ai_wf_context_free(NULL);
    ai_wf_context_set(NULL, "k", "v");
    assert(ai_wf_context_get(NULL, "k") == NULL);

    csilk_json_t* params = csilk_json_object();
    csilk_json_add_number(params, "amount", 42.5);
    csilk_json_add_string(params, "mode", "daily");
    ai_wf_context_t* ctx = ai_wf_context_create(NULL, 11, 22, params);
    assert(ctx != NULL);
    assert(ctx->pool == NULL);
    assert(ctx->user_id == 11);
    assert(ctx->session_id == 22);
    assert(ctx->params != params);
    assert(ctx->shared_state != NULL && csilk_json_is_object(ctx->shared_state));
    assert(csilk_json_object_size(ctx->shared_state) == 0);
    assert(csilk_json_get_number(ctx->params, "amount") == 42.5);
    assert(strcmp(csilk_json_get_string(ctx->params, "mode"), "daily") == 0);

    csilk_json_free(params);
    assert(csilk_json_get_number(ctx->params, "amount") == 42.5);

    assert(ai_wf_context_get(ctx, "missing") == NULL);
    ai_wf_context_set(ctx, "step", "loaded");
    assert(strcmp(ai_wf_context_get(ctx, "step"), "loaded") == 0);
    ai_wf_context_set(ctx, "empty", NULL);
    assert(ai_wf_context_get(ctx, "empty") != NULL);
    assert(strcmp(ai_wf_context_get(ctx, "empty"), "") == 0);
    ai_wf_context_set(ctx, NULL, "ignored");
    assert(ai_wf_context_get(ctx, NULL) == NULL);
    ai_wf_context_free(ctx);

    ctx = ai_wf_context_create(NULL, 1, 2, NULL);
    assert(ctx != NULL);
    assert(ctx->params != NULL && csilk_json_is_object(ctx->params));
    assert(csilk_json_object_size(ctx->params) == 0);
    assert(ctx->shared_state != NULL && csilk_json_is_object(ctx->shared_state));
    ai_wf_context_free(ctx);
    printf("[PASS] workflow context params copy and shared state set/get\n");
}

static void
test_workflow_engine_registry(void)
{
    ai_workflow_engine_init();
    assert(ai_workflow_register(NULL) == -1);
    ai_workflow_graph_t bad = {0};
    assert(ai_workflow_register(&bad) == -1);
    assert(ai_workflow_find(NULL) == NULL);
    assert(ai_workflow_find("does-not-exist") == NULL);

    csilk_json_t* all = ai_workflow_get_all_definitions_json();
    assert(all != NULL && csilk_json_is_array(all));
    assert(csilk_json_array_size(all) == 0);
    csilk_json_free(all);

    ai_workflow_graph_t alpha = {0};
    alpha.id = "wf_test_alpha";
    alpha.title = "Alpha";
    alpha.description = "Alpha description";
    alpha.icon = "star";
    alpha.node_count = 2;
    alpha.nodes[0].node_id = "step_one";
    alpha.nodes[0].title = "Step One";
    alpha.nodes[0].description = "First step";
    alpha.nodes[1].node_id = "step_two";
    alpha.nodes[1].title = "Step Two";
    alpha.nodes[1].description = "Second step";
    assert(ai_workflow_register(&alpha) == 0);

    const ai_workflow_graph_t* found = ai_workflow_find("wf_test_alpha");
    assert(found != NULL);
    assert(strcmp(found->id, "wf_test_alpha") == 0);
    assert(found->node_count == 2);
    assert(strcmp(found->nodes[0].node_id, "step_one") == 0);

    all = ai_workflow_get_all_definitions_json();
    assert(all != NULL && csilk_json_array_size(all) == 1);
    const csilk_json_t* w = csilk_json_array_get(all, 0);
    assert(strcmp(csilk_json_get_string(w, "id"), "wf_test_alpha") == 0);
    assert(strcmp(csilk_json_get_string(w, "title"), "Alpha") == 0);
    assert(strcmp(csilk_json_get_string(w, "description"), "Alpha description") == 0);
    assert(strcmp(csilk_json_get_string(w, "icon"), "star") == 0);
    assert(csilk_json_get_number(w, "step_count") == 2.0);
    const csilk_json_t* steps = csilk_json_get(w, "steps");
    assert(csilk_json_array_size(steps) == 2);
    const csilk_json_t* s0 = csilk_json_array_get(steps, 0);
    const csilk_json_t* s1 = csilk_json_array_get(steps, 1);
    assert(strcmp(csilk_json_get_string(s0, "step_id"), "step_one") == 0);
    assert(strcmp(csilk_json_get_string(s0, "title"), "Step One") == 0);
    assert(strcmp(csilk_json_get_string(s0, "description"), "First step") == 0);
    assert(strcmp(csilk_json_get_string(s1, "step_id"), "step_two") == 0);
    csilk_json_free(all);

    ai_workflow_graph_t alpha_v2 = alpha;
    alpha_v2.title = "Alpha v2";
    alpha_v2.node_count = 1;
    alpha_v2.nodes[0].node_id = "only_step";
    assert(ai_workflow_register(&alpha_v2) == 0);
    found = ai_workflow_find("wf_test_alpha");
    assert(found != NULL);
    assert(strcmp(found->title, "Alpha v2") == 0);
    assert(found->node_count == 1);
    assert(strcmp(found->nodes[0].node_id, "only_step") == 0);

    char ids[31][16];
    for (int i = 0; i < 31; i++) {
        snprintf(ids[i], sizeof(ids[i]), "wf_fill_%02d", i);
        ai_workflow_graph_t g = {0};
        g.id = ids[i];
        g.title = "Fill";
        g.description = "Filled";
        g.icon = "dot";
        assert(ai_workflow_register(&g) == 0);
    }
    ai_workflow_graph_t overflow = {0};
    overflow.id = "wf_overflow";
    overflow.title = "Overflow";
    overflow.description = "x";
    overflow.icon = "x";
    assert(ai_workflow_register(&overflow) == -1);
    assert(ai_workflow_find("wf_overflow") == NULL);
    assert(ai_workflow_register(&alpha_v2) == 0);

    all = ai_workflow_get_all_definitions_json();
    assert(all != NULL && csilk_json_array_size(all) == 32);
    csilk_json_free(all);
    printf("[PASS] workflow engine register/find/update/cap/definitions JSON\n");
}

int
main(void)
{
    test_workflow_context();
    test_workflow_engine_registry();
    printf("ALL ai-workflow tests PASSED\n");
    return 0;
}
