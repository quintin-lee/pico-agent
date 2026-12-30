#pragma once

/**
 * @file settings_usecases_priv.h
 * @brief Helpers shared between settings_usecases.c and
 *        settings_usecases_providers.c after the file-size split.
 */
#include "csilk/csilk.h"

/** Parse a JSON string array into a fresh NULL-terminated strdup'ed array. */
void parse_string_array(const csilk_json_t* arr, char*** out_ptrs, int* out_count);

/** Providers-array ingestion for the settings update use case (providers TU). */
int ai_settings_apply_providers_block(ai_config_t* cfg, const csilk_json_t* body,
                                      ai_usecase_result_t* out_res);
