#pragma once
#include "csilk/csilk.h"
#include "services/ai/workflow/graph.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the workflow engine registry
 */
void ai_workflow_engine_init(void);

/**
 * @brief Register a workflow definition
 */
int ai_workflow_register(const ai_workflow_graph_t* graph);

/**
 * @brief Find a workflow graph definition by ID
 */
const ai_workflow_graph_t* ai_workflow_find(const char* workflow_id);

/**
 * @brief Get a JSON array of all registered workflow definitions
 */
csilk_json_t* ai_workflow_get_all_definitions_json(void);

#ifdef __cplusplus
}
#endif
