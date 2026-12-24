#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Run the NDJSON JSON-RPC 2.0 app-server over stdin/stdout:
 *        `pico-agent app-server [--cwd <dir>] [--sandbox <mode>] [--approval <policy>] [--config <path>]`
 */
int pico_app_server_run(int argc, char** argv);

#ifdef __cplusplus
}
#endif
