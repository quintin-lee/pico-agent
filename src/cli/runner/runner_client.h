#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Run the local runner client that connects to a cloud pico-agent server
 *        and executes dispatched coding tools strictly inside the local workspace:
 *        `pico-agent runner --server <url> [options]`
 */
int pico_runner_run(int argc, char** argv);

#ifdef __cplusplus
}
#endif
