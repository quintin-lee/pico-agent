#pragma once
#include "csilk/csilk.h"
#include "services/ai/policy/risk.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fine-grained path/command approval gates (P1-3).
 *
 * These gates complement (never weaken) the bwrap/Landlock sandbox. They force
 * a secondary confirmation when a tool call would touch sensitive files, write
 * outside the workspace, or run an unresolvable / out-of-workspace shell delete.
 */
typedef enum {
    AI_PATH_GATE_NONE = 0,          /**< no gate triggered */
    AI_PATH_GATE_SENSITIVE_READ,    /**< read of a sensitive/secret file */
    AI_PATH_GATE_WRITE_OUTSIDE,     /**< write target outside workspace */
    AI_PATH_GATE_WRITE_SENSITIVE,   /**< write to a sensitive/secret file */
    AI_PATH_GATE_WRITE_ESCAPE,      /**< write path escapes workspace via '..' */
    AI_PATH_GATE_BASH_OUTSIDE,      /**< shell rm target outside workspace */
    AI_PATH_GATE_BASH_UNRESOLVED,   /**< shell rm target unresolvable (fail-closed) */
    AI_PATH_GATE_BASH_SENSITIVE,    /**< shell rm target is a sensitive path (any location) */
} ai_path_gate_type_t;

typedef struct {
    ai_path_gate_type_t type;
    ai_risk_level_t     risk;
    bool                force_confirmation;
    char                reason[256];
} ai_path_gate_result_t;

/**
 * @brief Assess a tool call against the path/command gates.
 *
 * @param workspace_root absolute workspace root (may be NULL/empty to disable)
 * @param tool_name       tool being invoked
 * @param args            parsed tool arguments
 * @return gate result; caller need not free (reason is inline).
 */
ai_path_gate_result_t ai_path_gate_assess(const char*        workspace_root,
                                          const char*        tool_name,
                                          const csilk_json_t* args);

/** Record an "Always" grant for a canonical directory (in-session memory). */
void ai_path_gate_grant_dir(const char* workspace_root, const char* dir);

/** True if a canonical directory has an active "Always" grant. */
bool ai_path_gate_dir_granted(const char* workspace_root, const char* dir);

/** Clear all "Always" grants (tests / session reset). */
void ai_path_gate_clear_grants(void);

#ifdef __cplusplus
}
#endif
