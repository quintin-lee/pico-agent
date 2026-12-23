#pragma once

#include "common/ai_trace.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_OTEL_MAX_HEADERS 8

typedef struct {
    bool   enabled;
    char   endpoint[512];
    char   traces_endpoint[512];
    char   metrics_endpoint[512];
    char   service_name[128];
    char   environment[64];
    char   header_keys[AI_OTEL_MAX_HEADERS][64];
    char   header_vals[AI_OTEL_MAX_HEADERS][256];
    size_t header_count;
    bool   log_user_prompt;
} ai_otel_config_t;

/**
 * @brief Configure OTLP/HTTP JSON exporter from standard OTel environment variables.
 */
void ai_otel_init_from_env(void);

/**
 * @brief Configure OTLP/HTTP JSON exporter from layered config (with env fallbacks
 *        and ${ENV_VAR} expansion in header values).
 */
void ai_otel_configure(const ai_otel_config_t* cfg);

/**
 * @brief Check whether OTLP export is currently enabled.
 */
bool ai_otel_is_enabled(void);

/**
 * @brief Check whether exporting prompt/completion bodies is enabled.
 */
bool ai_otel_log_user_prompt_enabled(void);

/**
 * @brief Build standard OTLP/HTTP JSON traces payload (resourceSpans). Heap-allocated.
 */
char* ai_otel_build_traces_payload_json(const ai_trace_t* trace, const ai_otel_config_t* cfg);

/**
 * @brief Build standard OTLP/HTTP JSON metrics payload (resourceMetrics). Heap-allocated.
 */
char* ai_otel_build_metrics_payload_json(const ai_trace_t* trace, const ai_otel_config_t* cfg);

/**
 * @brief Non-blocking enqueue of trace/metrics export to background worker thread.
 */
void ai_otel_export_trace(const ai_trace_t* trace);

/**
 * @brief Flush pending exports (up to timeout_ms) and join background worker cleanly.
 */
void ai_otel_flush_and_shutdown(int timeout_ms);

#ifdef __cplusplus
}
#endif
