#pragma once
#include "csilk/csilk.h"
#include "services/ai/workflow/graph.h"
#include "services/ai/workflow/context.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Execute a workflow graph and stream execution status and diagnostic report via SSE (Server-Sent Events)
 * @param c HTTP context
 * @param graph workflow graph definition
 * @param ctx execution context
 * @return 0 completed successfully, -1 failure
 */
int
ai_workflow_execute_stream(csilk_ctx_t* c, const ai_workflow_graph_t* graph, ai_wf_context_t* ctx);

#ifdef __cplusplus
}
#endif
