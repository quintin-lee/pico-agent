#pragma once

#include "common/db.h"
#include "infrastructure/repositories/auth_repo_impl.h"

void auth_repo_impl_priv_populate_user_from_row(const csilk_json_t* row, mf_user_t* out_user);
