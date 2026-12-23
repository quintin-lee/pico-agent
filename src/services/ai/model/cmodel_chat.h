#pragma once

/**
 * @file cmodel_chat.h
 * @brief Direct cmodel async+poll chat adapter with immediate cooperative cancellation.
 *
 * Upstream pinned csilk-ai v2.1.1 does not expose cancellation on
 * csilk_ai_chat_request_t and passes NULL for cmodel's cancel_token. This
 * module drives cmodel's async API (cm_chat_stream_async / cm_chat_async)
 * with a short cm_client_poll() interval and calls cm_request_cancel() as soon
 * as cancel_token or the bound async SSE channel signals disconnect.
 */

#include "csilk/drivers/ai.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ai_cmodel_client ai_cmodel_client_t;

/**
 * @brief Extended request/response metadata carried alongside csilk_ai_chat_*
 *        without modifying upstream csilk-ai or cmodel ABI.
 */
typedef struct {
    /* Request extensions */
    const char* prompt_cache_key;
    const char* previous_response_id;
    const char* service_tier;      /* "fast" (-> "priority"), "priority", "flex", or NULL */
    const char* text_verbosity;    /* "low" | "medium" | "high" | NULL (Responses API) */
    const char* reasoning_summary; /* "auto" | "concise" | "detailed" | "none" | NULL (Responses API) */
    bool        enable_prompt_cache;
    bool        responses_store;
    /* Response outputs */
    int         cached_tokens;
    int         reasoning_tokens;
    bool        usage_available;
    char        response_id[128];
} ai_cmodel_chat_ext_t;

bool ai_cmodel_driver_supported(const char* driver_name);

ai_cmodel_client_t* ai_cmodel_client_create(const char* driver_name,
                                            const char* api_key,
                                            const char* base_url);

void ai_cmodel_client_destroy(ai_cmodel_client_t* client);

int ai_cmodel_client_chat(ai_cmodel_client_t*            client,
                          const csilk_ai_chat_request_t* req,
                          csilk_ai_chat_response_t*      res,
                          volatile bool*                 cancel_token);

int ai_cmodel_client_chat_ex(ai_cmodel_client_t*            client,
                             const csilk_ai_chat_request_t* req,
                             csilk_ai_chat_response_t*      res,
                             ai_cmodel_chat_ext_t*          ext,
                             volatile bool*                 cancel_token);

/**
 * @brief Build provider_options_json for a driver/request/extension tuple (heap-allocated or NULL).
 */
char* ai_cmodel_build_provider_options_json(const char*                    driver_name,
                                            const csilk_ai_chat_request_t* req,
                                            const ai_cmodel_chat_ext_t*    ext);

#ifdef __cplusplus
}
#endif
