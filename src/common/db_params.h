#pragma once

/**
 * @file db_params.h
 * @brief Lightweight typed SQL parameter constructors wrapping csilk_db_param_t.
 *
 * Includes only csilk/drivers/db.h so standalone CLIs (e.g. delete-user /
 * user_purge*.c) can bind native SQL types without pulling in pico_agent_core.
 */

#include "csilk/drivers/db.h"
#include <stdint.h>

static inline csilk_db_param_t
db_param_i64(int64_t val)
{
    return (csilk_db_param_t){.kind = CSILK_DB_PARAM_INT64, .int64_val = val};
}

static inline csilk_db_param_t
db_param_f64(double val)
{
    return (csilk_db_param_t){.kind = CSILK_DB_PARAM_DOUBLE, .double_val = val};
}

static inline csilk_db_param_t
db_param_text(const char* val)
{
    return (csilk_db_param_t){.kind = CSILK_DB_PARAM_TEXT, .text_val = val ? val : ""};
}

static inline csilk_db_param_t
db_param_nullable_text(const char* val)
{
    if (!val) {
        return (csilk_db_param_t){.kind = CSILK_DB_PARAM_NULL};
    }
    return (csilk_db_param_t){.kind = CSILK_DB_PARAM_TEXT, .text_val = val};
}

static inline csilk_db_param_t
db_param_null(void)
{
    return (csilk_db_param_t){.kind = CSILK_DB_PARAM_NULL};
}
