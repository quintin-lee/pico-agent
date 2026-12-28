#pragma once

#include "csilk/csilk.h"

/**
 * @file cloud_automation_controller.h
 * @brief HTTP surface for server-side cloud automations (JWT-protected).
 *
 * Routes (registered under the /api JWT group by server bootstrap):
 *   GET    /api/ai/automations            list definitions for the user
 *   POST   /api/ai/automations            create a definition
 *   PUT    /api/ai/automations/:id        update / enable / disable
 *   DELETE /api/ai/automations/:id        remove a definition
 *   POST   /api/ai/automations/:id/run    trigger an immediate manual run
 *   GET    /api/ai/automations/:id/runs   paged run history
 */

void register_cloud_automation_routes(csilk_app_t* app);