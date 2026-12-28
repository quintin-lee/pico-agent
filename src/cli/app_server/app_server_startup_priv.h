#pragma once

#include "cli/app_server/app_server_priv.h"

/**
 * @file app_server_startup_priv.h
 * @brief Internal helpers for the app-server startup path (app_server_startup.c).
 */

/**
 * @brief Parse app-server CLI arguments into a flat option struct.
 * @return 0 when parsing succeeded and the caller should continue,
 *         1 when the process should exit successfully (--help),
 *        -1 on a parse error.
 */
typedef struct {
    const char*          cwd;
    const char*          profile;
    const char*          extra_dirs[AI_MAX_EXTRA_WRITABLE_DIRS];
    size_t               extra_cnt;
    bool                 has_sb;
    bool                 has_ap;
    ai_sandbox_mode_t    sandbox;
    ai_approval_policy_t approval;
    const char*          config_path;
    const char*          listen_url;
    bool                 strict_config;
    bool                 ignore_user_config;
    bool                 ignore_rules;
    bool                 thread_host;
} app_srv_opts_t;

int app_srv_parse_args(int argc, char** argv, app_srv_opts_t* out);

/**
 * @brief Apply the loaded coding config to the global coding subsystems
 *        (exec policy, hooks, MCP pool, subagents, context overrides, ...).
 *        Startup-only; the runtime config reload path applies a subset.
 */
void app_srv_startup_apply_coding_config(app_server_t* srv, const char* profile);

/**
 * @brief Enforce enterprise requirements (sandbox / approval / web search)
 *        against the server's current settings.
 * @return true when the server may start, false when startup must abort
 *         (the diagnostic is printed to stderr).
 */
bool app_srv_startup_enforce_requirements(app_server_t* srv,
                                          bool has_sb,
                                          bool has_ap,
                                          char* err_buf,
                                          size_t err_cap);