#pragma once

#include <stdbool.h>
#include <stddef.h>

int coding_config_store_priv_resolve_target_path(bool        workspace,
                                                 const char* workspace_root,
                                                 char*       out_dir,
                                                 size_t      dir_cap,
                                                 char*       out_path,
                                                 size_t      path_cap,
                                                 char*       err_buf,
                                                 size_t      err_cap);
