#pragma once

#include "services/ai/coding/context/coding_task_ledger.h"
#include "services/ai/tools/context.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Record a newly started background task in the session task ledger. No-op
 *  when the tool context has no persistent task session id. */
void coding_bg_ledger_report_start(const ai_tool_context_t* ctx,
                                   const char*              proc_id,
                                   const char*              kind,
                                   const char*              command,
                                   int64_t                  hard_limit_secs);

/** Finish a background task, recording a pending closure with explicit reason
 *  and exit code metadata. */
void coding_bg_ledger_report_closed(const ai_tool_context_t*    ctx,
                                    const char*                 proc_id,
                                    coding_task_close_reason_t  reason,
                                    bool                        has_exit_code,
                                    int                         exit_code);

/** Convenience finish: normal detached exit without exit-code metadata. */
void coding_bg_ledger_report_end(const ai_tool_context_t* ctx, const char* proc_id);

#ifdef __cplusplus
}
#endif
