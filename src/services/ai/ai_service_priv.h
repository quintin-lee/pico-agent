#pragma once

#include "services/ai/ai_service_internal.h"

typedef struct {
    csilk_json_t*     body;
    ai_config_t*      cfg;
    csilk_db_pool_t*  pool;
    int64_t           user_id;
    int64_t           sid;
    int64_t           user_msg_id;
    int               regenerate;
    double            req_temperature;
    bool              has_req_temperature;
    int               req_max_tokens;
    double            req_top_p;
    bool              has_enable_thinking;
    bool              enable_thinking;
    ai_privacy_mode_t effective_mode;
    char              provider_id[64];
    char              model_buf[128];
    int               image_count;
    const char*       image_urls[AI_VISION_MAX_IMAGES];
    const char*       effective_content;
    char              runner_id[64];
} ai_chat_async_job_t;

void ai_service_priv_utf8_truncate(char* str, size_t max_chars, size_t max_bytes);
void ai_service_priv_chat_async_cleanup(void* raw);
void ai_service_priv_chat_async_run(csilk_ctx_t* c, void* raw);
