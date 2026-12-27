#include "services/ai/tools/validation.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static void
val_set_code(char* code_buf, size_t code_sz, const char* code)
{
    if (code_buf && code_sz > 0) {
        snprintf(code_buf, code_sz, "%s", code ? code : "");
    }
}

static void
val_set_field(char* field_buf, size_t field_sz, const char* field)
{
    if (field_buf && field_sz > 0) {
        snprintf(field_buf, field_sz, "%s", field ? field : "");
    }
}

static const char*
val_schema_type_hint(const csilk_json_t* pdef)
{
    if (!pdef || !csilk_json_is_object(pdef)) {
        return NULL;
    }
    const char* t = csilk_json_get_string(pdef, "type");
    if (t && t[0]) {
        return t;
    }
    return NULL;
}

int
ai_tool_validate_args_ex(const csilk_json_t* schema,
                         const csilk_json_t* args,
                         char*               err_buf,
                         size_t              err_sz,
                         char*               code_buf,
                         size_t              code_sz,
                         char*               field_buf,
                         size_t              field_sz)
{
    if (err_buf && err_sz > 0) {
        err_buf[0] = '\0';
    }
    val_set_code(code_buf, code_sz, "");
    val_set_field(field_buf, field_sz, "");

    if (!args || !csilk_json_is_object(args)) {
        val_set_code(code_buf, code_sz, "parse_error");
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "Invalid arguments: expected JSON object");
        }
        return -1;
    }

    if (!schema) {
        return 0;
    }

    const csilk_json_t* props = csilk_json_get(schema, "properties");

    /* 1. Check required fields (with expected-type hint) */
    const csilk_json_t* req = csilk_json_get(schema, "required");
    if (req && csilk_json_is_array(req)) {
        size_t n = csilk_json_array_size(req);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* ritem = csilk_json_array_get(req, i);
            const char*         req_name = csilk_json_string_value(ritem);
            if (!req_name) {
                continue;
            }
            const csilk_json_t* val = csilk_json_get(args, req_name);
            if (!val || csilk_json_is_null(val)) {
                val_set_code(code_buf, code_sz, "missing_field");
                val_set_field(field_buf, field_sz, req_name);
                const csilk_json_t* pdef = props ? csilk_json_get(props, req_name) : NULL;
                const char*         th = val_schema_type_hint(pdef);
                if (err_buf && err_sz > 0) {
                    if (th) {
                        snprintf(err_buf,
                                 err_sz,
                                 "Missing required field: '%s' (expected %s). Provide it and retry",
                                 req_name,
                                 th);
                    } else {
                        snprintf(err_buf,
                                 err_sz,
                                 "Missing required field: '%s'. Provide it and retry",
                                 req_name);
                    }
                }
                return -1;
            }
            if (csilk_json_is_string(val)) {
                const char* s = csilk_json_string_value(val);
                if (!s || !s[0]) {
                    val_set_code(code_buf, code_sz, "missing_field");
                    val_set_field(field_buf, field_sz, req_name);
                    if (err_buf && err_sz > 0) {
                        snprintf(err_buf,
                                 err_sz,
                                 "Required field '%s' cannot be empty. Provide a non-empty value and retry",
                                 req_name);
                    }
                    return -1;
                }
            }
        }
    }

    /* 2. Check property enums and reject unknown fields when explicitly disallowed. */
    const csilk_json_t* ap = csilk_json_get(schema, "additionalProperties");
    bool                reject_unknown = ap && csilk_json_is_bool(ap) && !csilk_json_bool_value(ap);
    if (props && csilk_json_is_object(props)) {
        size_t arg_cnt = csilk_json_object_size(args);
        for (size_t i = 0; i < arg_cnt; i++) {
            const char*         key = csilk_json_object_key(args, i);
            const csilk_json_t* val = csilk_json_object_val(args, i);
            if (!key || !val || csilk_json_is_null(val)) {
                continue;
            }
            const csilk_json_t* pdef = csilk_json_get(props, key);
            if (!pdef || !csilk_json_is_object(pdef)) {
                if (reject_unknown) {
                    char allowed[512];
                    allowed[0] = '\0';
                    size_t used = 0;
                    size_t pcnt = csilk_json_object_size(props);
                    size_t shown = 0;
                    for (size_t k = 0; k < pcnt && shown < 20; k++) {
                        const char* pk = csilk_json_object_key(props, k);
                        if (!pk || !pk[0]) {
                            continue;
                        }
                        int n = snprintf(allowed + used,
                                         sizeof(allowed) - used,
                                         "%s%s",
                                         shown > 0 ? ", " : "",
                                         pk);
                        if (n < 0 || (size_t)n >= sizeof(allowed) - used) {
                            break;
                        }
                        used += (size_t)n;
                        shown++;
                    }
                    val_set_code(code_buf, code_sz, "unknown_field");
                    val_set_field(field_buf, field_sz, key);
                    if (err_buf && err_sz > 0) {
                        if (allowed[0]) {
                            snprintf(err_buf,
                                     err_sz,
                                     "Unexpected field '%s'. Allowed fields: %s",
                                     key,
                                     allowed);
                        } else {
                            snprintf(err_buf, err_sz, "Unexpected field '%s'", key);
                        }
                    }
                    return -1;
                }
                continue;
            }
            const csilk_json_t* enum_arr = csilk_json_get(pdef, "enum");
            if (enum_arr && csilk_json_is_array(enum_arr) && csilk_json_array_size(enum_arr) > 0) {
                if (!csilk_json_is_string(val)) {
                    val_set_code(code_buf, code_sz, "type_mismatch");
                    val_set_field(field_buf, field_sz, key);
                    if (err_buf && err_sz > 0) {
                        snprintf(err_buf, err_sz, "Field '%s' must be one of enum strings", key);
                    }
                    return -1;
                }
                const char* sv = csilk_json_string_value(val);
                if (!sv || !sv[0]) {
                    continue;
                }
                bool   matched = false;
                size_t en = csilk_json_array_size(enum_arr);
                for (size_t j = 0; j < en; j++) {
                    const csilk_json_t* ev = csilk_json_array_get(enum_arr, j);
                    const char*         es = csilk_json_string_value(ev);
                    if (es && strcmp(sv, es) == 0) {
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    char allowed[512];
                    allowed[0] = '\0';
                    size_t used = 0;
                    size_t shown = 0;
                    for (size_t j = 0; j < en && shown < 20; j++) {
                        const csilk_json_t* ev = csilk_json_array_get(enum_arr, j);
                        const char*         es = csilk_json_string_value(ev);
                        if (!es) {
                            continue;
                        }
                        int n = snprintf(allowed + used,
                                         sizeof(allowed) - used,
                                         "%s%s",
                                         shown > 0 ? ", " : "",
                                         es);
                        if (n < 0 || (size_t)n >= sizeof(allowed) - used) {
                            break;
                        }
                        used += (size_t)n;
                        shown++;
                    }
                    val_set_code(code_buf, code_sz, "invalid_value");
                    val_set_field(field_buf, field_sz, key);
                    if (err_buf && err_sz > 0) {
                        if (allowed[0]) {
                            snprintf(err_buf,
                                     err_sz,
                                     "Invalid enum value '%s' for field '%s'. Allowed values: %s",
                                     sv,
                                     key,
                                     allowed);
                        } else {
                            snprintf(err_buf,
                                     err_sz,
                                     "Invalid enum value '%s' for field '%s'",
                                     sv,
                                     key);
                        }
                    }
                    return -1;
                }
            }
        }
    }

    return 0;
}

int
ai_tool_validate_args(const csilk_json_t* schema,
                      const csilk_json_t* args,
                      char*               err_buf,
                      size_t              err_sz)
{
    return ai_tool_validate_args_ex(schema, args, err_buf, err_sz, NULL, 0, NULL, 0);
}

csilk_json_t*
ai_tool_normalize_args(const csilk_json_t* schema, const csilk_json_t* args)
{
    (void)schema;
    if (!args) {
        return csilk_json_object();
    }
    return csilk_json_copy((csilk_json_t*)args);
}
