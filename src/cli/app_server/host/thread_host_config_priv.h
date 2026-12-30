#pragma once

/**
 * @file thread_host_config_priv.h
 * @brief Shared helpers between thread_host_config.c (config read/update/trust/
 *        features) and thread_host_config_diag.c (hooks/models/doctor) after the
 *        file-size split of the original translation unit.
 */

#include "cli/app_server/host/thread_host_repo_priv.h"

#include <stddef.h>

/* thread_host_config.c */
void th_load_cfg_for_ws(thread_host_t* h, const char* ws, pico_coding_config_t* out);
size_t th_count_hooks(const ai_coding_hooks_t* hk);