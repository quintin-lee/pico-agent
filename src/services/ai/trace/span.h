#pragma once
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AI_SPAN_LLM = 0,     /**< LLM inference call span */
    AI_SPAN_TOOL = 1,    /**< Function Calling tool execution span */
    AI_SPAN_WORKFLOW = 2 /**< workflow step execution span */
} ai_span_type_t;

typedef struct {
    char            name[64];
    ai_span_type_t  type;
    struct timespec start_time;
    struct timespec end_time;
    long            duration_ms;
    int             tokens;
    char            status[16];
    char*           error;
} ai_span_t;

/**
 * @brief Start a new execution span
 */
void ai_span_start(ai_span_t* span, const char* name, ai_span_type_t type);

/**
 * @brief End an execution span and compute its duration
 */
void ai_span_finish(ai_span_t* span, const char* status, const char* error);

#ifdef __cplusplus
}
#endif
