#pragma once
#include "services/ai/tools/registry.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_TOOL_MAX_PARAMS 16
#define AI_TOOL_MAX_ENUM_VALUES 12

/**
 * @brief Declarative tool argument configuration
 */
typedef struct {
    const char* name;
    const char* type; /* "string", "number", "integer", "boolean", "array", "object" */
    const char* description;
    bool        required;
    const char* enum_values[AI_TOOL_MAX_ENUM_VALUES]; /* NULL-terminated; first element NULL means a plain field */
} ai_tool_param_spec_t;

/**
 * @brief Config-driven tool registration declaration
 */
typedef struct {
    const char*           name;
    const char*           description;
    const char*           action_type; /* Optional: bound confirm_* action_type */
    ai_permission_level_t permission;
    ai_risk_level_t       risk;
    bool                  is_mutation;
    bool                  ratio_only_allowed;
    bool                  requires_id;
    bool                  internal_only;
    ai_tool_validate_fn   validate;
    ai_tool_execute_fn    execute;
    const char*           raw_schema_json; /* Optional: raw JSON text of a complex nested Schema */
    size_t                param_count;
    ai_tool_param_spec_t  params[AI_TOOL_MAX_PARAMS];
} ai_tool_spec_t;

#define AI_TOOL_PARAM(n, t, d) {.name = (n), .type = (t), .description = (d), .required = false}

#define AI_TOOL_PARAM_REQ(n, t, d) {.name = (n), .type = (t), .description = (d), .required = true}

#define AI_TOOL_PARAM_ENUM(n, d, req, ...)                                                         \
    {                                                                                              \
        .name = (n), .type = "string", .description = (d), .required = (req), .enum_values = {     \
            __VA_ARGS__,                                                                           \
            NULL                                                                                   \
        }                                                                                          \
    }

/**
 * @brief Construct a JSON Schema object from a declarative config
 */
csilk_json_t* ai_tool_spec_build_schema(const ai_tool_spec_t* spec);

/**
 * @brief Register a single declarative tool config
 */
int ai_tool_register_spec(const ai_tool_spec_t* spec);

/**
 * @brief Batch-register a declarative tool config table
 */
int ai_tool_register_specs(const ai_tool_spec_t* specs, size_t count);

#ifdef __cplusplus
}
#endif
