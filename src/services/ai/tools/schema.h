#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create a top-level object-type JSON Schema
 */
csilk_json_t* ai_schema_create_object(void);

/**
 * @brief Add a basic field property description to a Schema
 * @param schema Schema object
 * @param name field name
 * @param type type (string, number, integer, boolean, array, object)
 * @param description description info
 */
void ai_schema_add_prop(csilk_json_t* schema,
                        const char*   name,
                        const char*   type,
                        const char*   description);

/**
 * @brief Add an enum-value field description to a Schema
 */
void ai_schema_add_prop_enum(csilk_json_t*      schema,
                             const char*        name,
                             const char*        description,
                             const char* const* enum_values,
                             size_t             enum_count);

/**
 * @brief Add a required-fields list to a Schema
 */
void ai_schema_add_required(csilk_json_t* schema, const char* name);

#ifdef __cplusplus
}
#endif
