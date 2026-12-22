#pragma once
#include "common/pool_fwd.h"
#include "csilk/csilk.h"
#include <stdint.h>

/** @brief Load global AI settings JSON from DB */
char* mf_ai_settings_repo_load(csilk_db_pool_t* pool);

/** @brief Save global AI settings JSON to DB */
int mf_ai_settings_repo_save(csilk_db_pool_t* pool, const char* config_json);
