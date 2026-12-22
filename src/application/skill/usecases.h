#pragma once
#include "common/pool_fwd.h"
#include <stdint.h>
#include "csilk/csilk.h"
#include "application/skill/dtos.h"

#ifdef __cplusplus
extern "C" {
#endif

int skill_usecase_list(
    csilk_db_pool_t* pool, int64_t user_id, const char* category, int enabled_only, csilk_json_t** out_data);
int skill_usecase_list_paged(csilk_db_pool_t*          pool,
                             int64_t        user_id,
                             const char*    category,
                             int            enabled_only,
                             int64_t        page,
                             int64_t        page_size,
                             csilk_json_t** out_data,
                             int64_t*       out_total);
int skill_usecase_get(csilk_db_pool_t* pool, int64_t user_id, int64_t id, csilk_json_t** out_data);
int skill_usecase_create(csilk_db_pool_t*                        pool,
                         int64_t                      user_id,
                         const mf_skill_create_dto_t* dto,
                         int64_t*                     out_id);
int skill_usecase_update(csilk_db_pool_t* pool, int64_t user_id, int64_t id, const mf_skill_update_dto_t* dto);
int skill_usecase_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id);
int skill_usecase_toggle(csilk_db_pool_t* pool, int64_t user_id, int64_t id, int enabled);
int skill_usecase_test_execute(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, const char* args, csilk_json_t** out_res);
int skill_usecase_seed_defaults(csilk_db_pool_t* pool, int64_t user_id);
int skill_usecase_reset_defaults(csilk_db_pool_t* pool, int64_t user_id);
int
skill_usecase_import_markdown(csilk_db_pool_t* pool, int64_t user_id, const char* md_content, int64_t* out_id);
int skill_usecase_export_markdown(csilk_db_pool_t* pool, int64_t user_id, int64_t id, char** out_md);

#ifdef __cplusplus
}
#endif
