#include "application/skill/usecases.h"
#include "common/db.h"
#include <stddef.h>

/* pico-agent 不预置任何领域默认技能；技能由用户自行导入或由宿主应用注册。 */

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
