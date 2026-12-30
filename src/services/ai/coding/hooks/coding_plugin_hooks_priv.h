#pragma once

#include "services/ai/coding/hooks/coding_plugin_hooks.h"

#include <stdbool.h>
#include <stddef.h>

/* Internal helpers shared between plugin hook loader/trust/merge units. */
bool coding_plugin_hook_event_canonical(const char* raw, char* out, size_t cap);
bool coding_plugin_hook_manifest_meta(const char* pdir,
                                      char*       plugin_id,
                                      size_t      id_cap,
                                      const char** out_marketplace,
                                      char*       marketplace_buf,
                                      size_t      marketplace_cap);
bool coding_plugin_hook_scan_with_meta(const char*                pdir,
                                       const char*                plugin_id,
                                       coding_plugin_hook_list_t* out,
                                       char*                      plugin_name,
                                       size_t                     plugin_name_cap,
                                       char*                      marketplace,
                                       size_t                     marketplace_cap,
                                       char*                      err_buf,
                                       size_t                     err_cap);
void coding_plugin_hook_list_append_unique(coding_plugin_hook_list_t* list,
                                           const coding_plugin_hook_t* h);
int  coding_plugin_hook_mkdir_p(const char* path);
bool coding_plugin_hook_write_atomic(const char* path,
                                     const char* data,
                                     size_t      len,
                                     char*       err_buf,
                                     size_t      err_cap);
