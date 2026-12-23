/**
 * @file ai_memory_controller.h
 * @brief AI 长期记忆 HTTP 控制器
 */
#pragma once

#include "csilk/app/app.h"

#ifdef __cplusplus
extern "C" {
#endif

void register_ai_memory_routes(csilk_app_t* app);

#ifdef __cplusplus
}
#endif
