#pragma once

#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CODING_LSP_MAX_CUSTOM_SERVERS 16
#define CODING_LSP_MAX_ARGS           8

typedef struct {
    char   language[32];
    char   command[256];
    char   args[CODING_LSP_MAX_ARGS][256];
    size_t arg_count;
    bool   has_enabled;
    bool   enabled;
} coding_lsp_server_override_t;

typedef struct {
    bool                         enabled;
    int                          timeout_ms;
    int                          idle_ttl_sec;
    int                          max_servers;
    bool                         auto_diagnostics_on_patch;
    bool                         sandbox_enabled;
    bool                         allow_custom_commands;
    coding_lsp_server_override_t servers[CODING_LSP_MAX_CUSTOM_SERVERS];
    size_t                       server_count;
} coding_lsp_runtime_cfg_t;

typedef struct {
    const char*          workspace_root;
    const char* const*   extra_writable_dirs;
    size_t               extra_writable_dir_count;
    ai_sandbox_mode_t    sandbox_mode;
    const char*          action;
    const char*          resolved_path;
    const char*          language;
    int                  line;
    int                  column;
    const char*          symbol;
    const char*          query;
    const char*          direction;
    int                  max_results;
    int                  offset;
    const volatile bool* cancel_token;
} coding_lsp_query_req_t;

void          coding_lsp_runtime_cfg_default(coding_lsp_runtime_cfg_t* out);
void          coding_lsp_set_runtime_config(const coding_lsp_runtime_cfg_t* cfg);
void          coding_lsp_get_runtime_config(coding_lsp_runtime_cfg_t* out);
void          coding_lsp_set_enabled(bool enabled);
bool          coding_lsp_is_enabled(void);

csilk_json_t* coding_lsp_query(const coding_lsp_query_req_t* req);

csilk_json_t* coding_lsp_notify_file_saved(const char*          workspace_root,
                                           const char*          resolved_path,
                                           bool                 collect_diagnostics,
                                           int                  wait_ms,
                                           const volatile bool* cancel_token);

int           coding_lsp_document_symbols_if_active(const char*          workspace_root,
                                                    const char*          resolved_path,
                                                    int                  max_symbols,
                                                    const volatile bool* cancel_token,
                                                    csilk_json_t**       out_symbols,
                                                    int*                 out_total_lines,
                                                    bool*                out_truncated);

csilk_json_t* coding_lsp_detect_workspace(const char* workspace_root);
int           coding_lsp_pool_evict_idle(void);
int           coding_lsp_pool_shutdown(void);

/* Utility helpers exposed for unit tests and internal callers */
int           coding_lsp_path_to_uri(const char* abs_path, char* out, size_t cap);
int           coding_lsp_uri_to_path(const char* uri, char* out, size_t cap);
int           coding_lsp_resolve_utf16_col(const char* abs_path,
                                           int         line_1based,
                                           int         col_1based,
                                           const char* symbol,
                                           int*        out_col_0based_utf16);

#ifdef __cplusplus
}
#endif
