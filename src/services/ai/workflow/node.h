#pragma once
#include "services/ai/workflow/context.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef char* (*ai_wf_node_fn)(csilk_db_pool_t*    pool,
                               int64_t             user_id,
                               const csilk_json_t* params,
                               const char*         context_json);

/**
 * @brief Node execution precondition function
 * @param pool database connection pool
 * @param user_id user ID
 * @param shared_state accumulated context/shared-state JSON object of the current workflow
 * @return true allow execution, false skip this step
 */
typedef bool (*ai_wf_condition_fn)(csilk_db_pool_t*    pool,
                                   int64_t             user_id,
                                   const csilk_json_t* shared_state);

/**
 * @brief Node exception compensation rollback function (Saga reverse compensation)
 * @param pool database connection pool
 * @param user_id user ID
 * @param shared_state accumulated context/shared-state JSON object of the current workflow
 * @return 0 compensation succeeded, < 0 compensation failed
 */
typedef int (*ai_wf_compensate_fn)(csilk_db_pool_t*    pool,
                                   int64_t             user_id,
                                   const csilk_json_t* shared_state);

typedef struct {
    const char*         node_id;
    const char*         title;
    const char*         description;
    ai_wf_node_fn       execute;
    ai_wf_condition_fn  condition;   /**< precondition: if non-NULL and returns false, skip this step */
    ai_wf_compensate_fn compensate;  /**< failure compensation cleanup function: triggered in reverse order when a workflow aborts abnormally */
    int                 max_retries; /**< transient retry count, default 0 */
} ai_workflow_node_t;

#ifdef __cplusplus
}
#endif
