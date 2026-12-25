#pragma once

#include "csilk/app/app.h"

#ifdef __cplusplus
extern "C" {
#endif

int  runner_controller_init(int pool_threads);
void runner_controller_shutdown(void);
void register_runner_routes(csilk_app_t* app);

#ifdef __cplusplus
}
#endif
