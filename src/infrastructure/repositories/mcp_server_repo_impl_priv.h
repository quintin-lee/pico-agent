#pragma once

#include "common/db.h"
#include "infrastructure/repositories/mcp_server_repo_impl.h"

#include <stddef.h>

void mcp_server_repo_impl_priv_copy_json_col(const csilk_json_t* r,
                                             const char*         key,
                                             char*               dst,
                                             size_t              dst_sz);
