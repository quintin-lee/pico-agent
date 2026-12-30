#pragma once

#include "services/ai/coding/context/coding_task_ledger.h"

#include "csilk/csilk.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Internal helpers shared across the task ledger translation units. */

typedef bool (*coding_task_ledger_mutator_fn)(coding_task_ledger_t* led, void* ctx);

bool coding_task_ledger_mutate_locked(const char*                      path,
                                      coding_task_ledger_mutator_fn    fn,
                                      void*                            ctx);

bool coding_task_ledger_is_blank_or_dash(const char* s);
void coding_task_ledger_record_log_ref(coding_task_ledger_t* led,
                                       const char*           task_id,
                                       const char*           log_path);
void coding_task_ledger_append_pending_capped(coding_task_ledger_t*       led,
                                              const coding_task_closed_t* rec);

csilk_json_t* coding_task_ledger_to_json(const coding_task_ledger_t* led);
bool coding_task_ledger_from_json(csilk_json_t* root, coding_task_ledger_t* out);

#ifdef __cplusplus
}
#endif
