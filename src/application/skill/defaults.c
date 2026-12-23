#include "application/skill/usecases.h"
#include "common/db.h"
#include <stddef.h>

/* pico-agent does not preseed any domain default skills; skills are imported by users or registered by the host application. */

int
skill_usecase_seed_defaults(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    return 0;
}

int
skill_usecase_reset_defaults(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }
    return 0;
}
