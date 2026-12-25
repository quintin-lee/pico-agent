#pragma once

#include "cli/app_server/app_server_priv.h"

#include <stdbool.h>
#include <stddef.h>

#define APP_SRV_FS_MAX_FILE_BYTES (16 * 1024 * 1024)

int app_server_fs_priv_resolve_for_srv(app_server_t* srv,
                                       const char*   raw_path,
                                       bool          for_write,
                                       char*         out_abs,
                                       size_t        out_cap,
                                       char*         err_buf,
                                       size_t        err_cap);
int  app_server_fs_priv_mkdir_p(const char* path);
bool app_server_fs_priv_is_protected(const char* abs_path);
