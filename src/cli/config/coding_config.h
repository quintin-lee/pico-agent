#pragma once

#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/coding/lsp/coding_lsp.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_MAX_DOC_FALLBACK_NAMES 8
#define AI_MAX_CFG_LAYERS         8

typedef enum {
    PICO_CFG_ORIGIN_DEFAULT = 0,
    PICO_CFG_ORIGIN_USER = 1,
    PICO_CFG_ORIGIN_WORKSPACE = 2,
    PICO_CFG_ORIGIN_PROFILE = 3,
    PICO_CFG_ORIGIN_CLI = 4,
    PICO_CFG_ORIGIN_REQUIREMENTS = 5
} pico_cfg_origin_t;

typedef struct {
    bool                  loaded;
    char                  source_path[PATH_MAX];
    bool                  has_allowed_approval_policies;
    bool                  allowed_approval[4]; /* indexed by ai_approval_policy_t */
    bool                  has_allowed_sandbox_modes;
    bool                  allowed_sandbox[3];  /* indexed by ai_sandbox_mode_t */
    bool                  has_allowed_web_search_modes;
    bool                  allow_web_disabled;
    bool                  allow_web_cached;
    bool                  allow_web_live;
    bool                  has_allow_sandbox_network;
    bool                  allow_sandbox_network;
    char                  enforce_residency[32];
    ai_exec_policy_rule_t rules[AI_MAX_EXEC_POLICY_RULES];
    size_t                rule_count;
} pico_config_requirements_t;

typedef struct {
    char                  provider[64];
    char                  model[128];
    char                  reasoning_effort[16];
    char                  service_tier[16];            /* "" | "fast" | "priority" | "flex" */
    char                  model_reasoning_summary[16]; /* "" | "auto" | "concise" | "detailed" | "none" */
    bool                  has_sandbox;
    ai_sandbox_mode_t     sandbox;
    bool                  has_approval;
    ai_approval_policy_t  approval;
    int                   max_turns;
    bool                  auto_continue;
    int                   max_segments; /* 0 = unset (effective default 10) */
    int                   task_timeout_sec;
    int                   task_token_budget;
    double                task_cost_budget_usd;
    size_t                max_history_images;   /* outbound image budget high-water count (0 = unlimited) */
    size_t                max_history_image_mb; /* outbound image budget high-water decoded MB (0 = unlimited) */
    int                   context_window;
    bool                  has_thinking;
    bool                  enable_thinking;
    bool                  has_web_search;
    bool                  web_search;
    char                  web_search_mode[16]; /* "" | "disabled" | "cached" | "live" */
    int                   auto_compact_pct; /* 0=unset(default 80), -1=disabled, 40..95=threshold */
    bool                  has_bell;
    bool                  bell;
    bool                  tui_mouse_scroll;
    bool                  has_tui_alt_screen;
    bool                  tui_alt_screen;
    char                  tui_theme[24];       /* "" | "codex" | "nord" | "dracula" | ... */
    bool                  has_sandbox_network;
    bool                  sandbox_network_access;
    int                   project_doc_max_bytes; /* 0=default/env, 4096..131072 */
    char                  project_doc_fallback_filenames[AI_MAX_DOC_FALLBACK_NAMES][64];
    size_t                project_doc_fallback_count;
    char                  model_verbosity[16]; /* "" | "low" | "medium" | "high" */
    bool                  history_disabled;    /* true when history.persistence == "none" */
    char                  notify_cmd[512];
    bool                  has_env_policy;
    ai_shell_env_policy_t env_policy;
    char                  personality[24];
    char                  developer_instructions[2048];
    char                  model_instructions_file[PATH_MAX];
    ai_coding_hooks_t     hooks;
    bool                  has_hooks_enabled;
    bool                  hooks_enabled;
    bool                  has_mcp_pool;
    bool                  mcp_pool;
    bool                  has_mcp_lazy_startup;
    bool                  mcp_lazy_startup;
    bool                  has_lsp_enabled;
    bool                  lsp_enabled;
    int                   lsp_timeout_ms;
    int                   lsp_idle_ttl_sec;
    int                   lsp_max_servers;
    bool                  has_lsp_auto_diagnostics;
    bool                  lsp_auto_diagnostics;
    bool                  has_lsp_sandbox;
    bool                  lsp_sandbox;
    coding_lsp_server_override_t lsp_servers[CODING_LSP_MAX_CUSTOM_SERVERS];
    size_t                lsp_server_count;
    bool                  lsp_custom_commands_restricted;
    bool                  has_subagents_enabled;
    bool                  subagents_enabled;
    bool                  has_memories_enabled;
    bool                  memories_enabled;
    int                   memories_max_bytes;
    char                  otel_exporter[24];
    char                  otel_endpoint[512];
    char                  otel_traces_endpoint[512];
    char                  otel_metrics_endpoint[512];
    char                  otel_service_name[128];
    char                  otel_environment[64];
    char                  otel_header_keys[8][64];
    char                  otel_header_vals[8][256];
    size_t                otel_header_count;
    bool                  otel_log_user_prompt;
    bool                  has_subagent_auto_mode;
    char                  subagent_auto_mode[16];
    int                   subagent_max_concurrent;
    int                   subagent_max_depth;
    int                   subagent_default_max_turns;
    int                   subagent_job_max_runtime_sec;
    char                  profile[64];
    char                  workspace_trust_level[16]; /* "trusted", "untrusted", or "unset" */
    bool                  workspace_trust_restricted;
    char                  extra_writable_dirs[AI_MAX_EXTRA_WRITABLE_DIRS][PATH_MAX];
    size_t                extra_writable_dir_count;
    ai_exec_policy_rule_t exec_rules[AI_MAX_EXEC_POLICY_RULES];
    size_t                exec_rule_count;
    pico_cfg_origin_t     origin_model;
    pico_cfg_origin_t     origin_provider;
    pico_cfg_origin_t     origin_sandbox;
    pico_cfg_origin_t     origin_approval;
    pico_cfg_origin_t     origin_reasoning_effort;
    pico_cfg_origin_t     origin_service_tier;
    pico_cfg_origin_t     origin_max_turns;
    pico_cfg_origin_t     origin_web_search;
    pico_cfg_origin_t     origin_personality;
    pico_cfg_origin_t     origin_sandbox_network;
    char                  active_layer_paths[AI_MAX_CFG_LAYERS][PATH_MAX];
    char                  active_layer_types[AI_MAX_CFG_LAYERS][24];
    size_t                active_layer_count;
    bool                  requirements_enforced;
    char                  requirements_path[PATH_MAX];
} pico_coding_config_t;

typedef struct {
    bool strict;
    bool ignore_user_config;
    bool ignore_rules;
} pico_coding_config_load_opts_t;

void pico_coding_config_set_default_load_opts(const pico_coding_config_load_opts_t* opts);
void pico_coding_config_get_default_load_opts(pico_coding_config_load_opts_t* out);
void pico_coding_config_apply_lsp_runtime(const pico_coding_config_t* cfg);

const char*          pico_cfg_origin_to_string(pico_cfg_origin_t origin);
int                  pico_coding_requirements_load(pico_config_requirements_t* out,
                                                   bool                        strict,
                                                   char*                       err_buf,
                                                   size_t                      err_cap);
bool                 pico_coding_requirements_allows_sandbox(const pico_config_requirements_t* req,
                                                             ai_sandbox_mode_t                 mode);
bool                 pico_coding_requirements_allows_approval(const pico_config_requirements_t* req,
                                                              ai_approval_policy_t              pol);
bool                 pico_coding_requirements_allows_web_search(const pico_config_requirements_t* req,
                                                                const char*                       mode);
bool                 pico_coding_requirements_allows_sandbox_network(const pico_config_requirements_t* req,
                                                                     bool                              allow_net);
ai_sandbox_mode_t    pico_coding_requirements_clamp_sandbox(const pico_config_requirements_t* req,
                                                            ai_sandbox_mode_t                 requested,
                                                            bool*                             out_clamped);
ai_approval_policy_t pico_coding_requirements_clamp_approval(const pico_config_requirements_t* req,
                                                             ai_approval_policy_t              requested,
                                                             bool*                             out_clamped);
void                 pico_coding_requirements_clamp_web_search(const pico_config_requirements_t* req,
                                                               const char*                       requested,
                                                               char*                             out_mode,
                                                               size_t                            cap,
                                                               bool*                             out_clamped);
int                  pico_coding_requirements_enforce_config(const pico_config_requirements_t* req,
                                                             pico_coding_config_t*             cfg,
                                                             bool                              reject_violations,
                                                             char*                             err_buf,
                                                             size_t                            err_cap);
csilk_json_t*        pico_coding_requirements_to_json(const pico_config_requirements_t* req);

/**
 * @brief Parse a Codex-compatible TOML subset file into a csilk_json_t object tree.
 *        Caller owns the returned object and frees it with csilk_json_free().
 */
csilk_json_t* pico_coding_toml_parse_file(const char* path);
csilk_json_t* pico_coding_toml_parse_file_ex(const char* path,
                                             bool        strict,
                                             bool*       out_found,
                                             char*       err_buf,
                                             size_t      err_cap);

/**
 * @brief Load layered config with explicit load options (strict, ignore_user_config, ignore_rules).
 * @return 0 on success, -1 on strict validation/parse error (message written to err_buf).
 */
int pico_coding_config_load_ex(const char*                           workspace_root,
                               const char*                           profile_override,
                               const pico_coding_config_load_opts_t* opts,
                               pico_coding_config_t*                 out,
                               char*                                 err_buf,
                               size_t                                err_cap);

/**
 * @brief Load layered config from <pico_home>/config.json and
 *        <workspace_root>/.pico-agent/config.json, overlaying active profile.
 */
void pico_coding_config_load(const char*           workspace_root,
                             const char*           profile_override,
                             pico_coding_config_t* out);

/**
 * @brief Apply a single `-c key=value` override string to cfg.
 * @return 0 on success, -1 on unknown key or invalid value.
 */
int pico_coding_config_apply_override(pico_coding_config_t* cfg, const char* kv);

const char* pico_coding_config_get_trust(const char* workspace_root, char* out_buf, size_t cap);
bool        pico_coding_config_is_workspace_restricted(const char* workspace_root);
int         pico_coding_config_set_trust(const char* workspace_root,
                                         bool        trusted,
                                         char*       err_buf,
                                         size_t      err_cap);
int         pico_coding_config_persist_exec_rule(const char*           prefix,
                                                 ai_exec_rule_action_t action,
                                                 bool                  workspace,
                                                 const char*           workspace_root,
                                                 char*                 err_buf,
                                                 size_t                err_cap);
int         pico_coding_config_remove_exec_rule(const char* prefix,
                                                bool        workspace,
                                                const char* workspace_root,
                                                char*       err_buf,
                                                size_t      err_cap);
int pico_coding_config_set_subagent_auto_mode(const char* mode,
                                              bool        workspace,
                                              const char* workspace_root,
                                              char*       err_buf,
                                              size_t      err_cap);
int         pico_coding_config_set_feature(const char* name,
                                           bool        enabled,
                                           bool        workspace,
                                           const char* workspace_root,
                                           char*       err_buf,
                                           size_t      err_cap);
int         pico_coding_config_set_key(const char* key,
                                       const char* value,
                                       bool        workspace,
                                       const char* workspace_root,
                                       char*       err_buf,
                                       size_t      err_cap);

int         pico_coding_auth_save(const char* provider,
                                  const char* api_key,
                                  const char* base_url,
                                  const char* model,
                                  char*       err_buf,
                                  size_t      err_cap);
int         pico_coding_auth_load(const char* provider_override,
                                  char*       out_provider,
                                  size_t      prov_cap,
                                  char*       out_api_key,
                                  size_t      key_cap,
                                  char*       out_base_url,
                                  size_t      url_cap,
                                  char*       out_model,
                                  size_t      model_cap);
int         pico_coding_auth_remove(const char* provider_or_null,
                                    char*       err_buf,
                                    size_t      err_cap);
char*       pico_coding_auth_status_json(void);

#ifdef __cplusplus
}
#endif
