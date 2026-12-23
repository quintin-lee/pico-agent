#pragma once

#include <stdint.h>
#include <stdbool.h>

/**
 * @brief AI session entity (Domain AI Session Entity)
 * @note Strictly forbidden to depend on any external DB, transport protocol or JSON framework
 */
typedef struct mf_ai_session {
    int64_t id;
    int64_t user_id;
    char    title[128];
    char    model[64];
    char    provider[64];
    char    created_at[64];
    char    updated_at[64];
} mf_ai_session_t;

/**
 * @brief AI session message entity
 */
typedef struct mf_ai_message {
    int64_t id;
    int64_t session_id;
    char    role[32];
    char    content[2048];
    char    created_at[64];
} mf_ai_message_t;

/**
 * @brief AI provider configuration model
 */
typedef struct mf_ai_provider_config {
    char id[64];
    char name[128];
    char api_key[256];
    char base_url[256];
    char models[16][64];
    int  model_count;
} mf_ai_provider_config_t;

/**
 * @brief AI trace summary statistics entity
 */
typedef struct mf_ai_trace_summary {
    int64_t total_traces;
    int64_t total_prompt_tokens;
    int64_t total_completion_tokens;
    int64_t total_tokens;
    double  avg_latency_ms;
} mf_ai_trace_summary_t;
