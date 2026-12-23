#pragma once
#include "services/ai/policy/risk.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AI_AUDIT_STAGE_PROPOSAL = 0,     /**< proposal entry and draft generation phase */
    AI_AUDIT_STAGE_CONFIRMATION = 1, /**< explicit user confirmation phase */
    AI_AUDIT_STAGE_EXECUTION = 2,    /**< transaction execution phase */
    AI_AUDIT_STAGE_REJECTION = 3     /**< policy blocked or exception rejection phase */
} ai_audit_stage_t;

typedef struct {
    ai_audit_stage_t stage;
    int64_t          actor_id;
    int64_t          session_id;
    char             tool[64];
    char             arguments_hash[65];
    ai_risk_level_t  risk;
    int64_t          timestamp;
    bool             success;
    char             error_message[128];
    char             result_summary[256];
} ai_audit_record_t;

/**
 * @brief Record a structured audit log (auto-filters sensitive secrets/tokens, records only parameter digests and fingerprints)
 */
void ai_audit_log(const ai_audit_record_t* record);

/**
 * @brief Query the in-memory audit log list (for audit inspection and automated test verification)
 */
const ai_audit_record_t* ai_audit_get_recent(size_t* count);

/**
 * @brief Clear the in-memory audit log cache (mainly for unit tests)
 */
void ai_audit_clear(void);

#ifdef __cplusplus
}
#endif
