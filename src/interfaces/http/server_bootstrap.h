#pragma once

#include "common/pool_fwd.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct csilk_ctx_s csilk_ctx_t;
typedef struct pico_server_s pico_server_t;

typedef struct pico_server_options_s {
    int  port;
    int  workers;
    bool loopback_only;
} pico_server_options_t;

/** @brief Health-check handler (GET /healthz). */
void pico_healthz_handler(csilk_ctx_t* c);

/** @brief Create and fully initialize the agent server. */
int pico_server_create(const pico_server_options_t* opts,
                       pico_server_t**              out_srv,
                       char*                        err_buf,
                       size_t                       err_cap);

/** @brief Run the blocking libuv event loop. */
int pico_server_run(pico_server_t* srv);

/** @brief Request graceful shutdown from another thread. */
void pico_server_stop(pico_server_t* srv);

/** @brief Release all resources owned by the server. */
void pico_server_destroy(pico_server_t* srv);
