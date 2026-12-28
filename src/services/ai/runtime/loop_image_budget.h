#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "csilk/drivers/ai.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Outbound image-budget projection (JeikCode image_budget port).
 *
 * pico-agent stores images in conversation history as base64 data URLs inside
 * the message text. Long multimodal sessions accumulate them and can blow the
 * context window; this module trims the OLDEST image payloads from the
 * OUTBOUND message copy only (persisted history and UI rendering stay intact)
 * and replaces each trimmed payload with an anti-hallucination placeholder
 * telling the model the image was omitted and must not be guessed.
 *
 * Policy (mirrors JeikCode's hysteresis design):
 * - Zero rewrite while under both red lines (count and decoded MB), protecting
 *   KV-cache prefix hits;
 * - On breach, trim to the 50% low-water mark in one pass (no per-turn edge
 *   flapping);
 * - Trim frontier advances oldest-first (monotonic); the newest image is never
 *   trimmed;
 * - Only `data:<mime>;base64,` URLs are touched; other content passes through.
 */

typedef struct {
    size_t initial_count;   /* data-URL image slots found in the request   */
    size_t initial_bytes;   /* decoded-byte estimate of those slots        */
    size_t trimmed_count;   /* slots replaced by placeholders this pass    */
    size_t trimmed_bytes;   /* decoded bytes removed                       */
} loop_image_budget_stats_t;

/**
 * @brief Project the outbound message copy against the image budget.
 *
 * @param msgs        message array (modified IN PLACE; caller owns lifetime)
 * @param mc          message count
 * @param max_images  high-water image count (0 = unlimited)
 * @param max_mb      high-water decoded megabytes (0 = unlimited)
 * @param stats       optional out stats (may be NULL)
 * @return number of trimmed slots
 */
size_t loop_project_outbound_images(csilk_ai_message_t* msgs,
                                    size_t              mc,
                                    size_t              max_images,
                                    size_t              max_mb,
                                    loop_image_budget_stats_t* stats);

#ifdef __cplusplus
}
#endif