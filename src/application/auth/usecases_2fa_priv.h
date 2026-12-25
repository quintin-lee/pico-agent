#pragma once

#include "common/pool_fwd.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

size_t usecases_2fa_priv_normalize_code(const char* in,
                                        char*       out_clean,
                                        char*       out_digits,
                                        size_t      cap);

bool usecases_2fa_priv_replay_consume_db(csilk_db_pool_t* pool,
                                         int64_t          user_id,
                                         int64_t          matched_step);

bool usecases_2fa_priv_verify_lenient(const char* base32_secret,
                                      const char* code,
                                      uint64_t*   out_server_ts,
                                      int64_t*    out_matched_step);
