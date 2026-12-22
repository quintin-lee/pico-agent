#pragma once
#include "common/pool_fwd.h"

#include "application/ai/memory_usecases.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void mf_mem_set_err_out(int* out_code, char* out_msg, size_t msg_sz, int code, const char* msg);
bool mf_mem_is_valid_date_prefix(const char* s);
bool mf_mem_is_valid_status_val(const char* status);
bool mf_mem_is_valid_entity_type(const char* t);
csilk_json_t* mf_mem_build_snapshot(const csilk_json_t* row);
int           mf_mem_check_ledger_perm(csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, bool need_write);
