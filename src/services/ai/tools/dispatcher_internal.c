/**
 * @file dispatcher_internal.c
 * @brief Tool-result classification helpers split out of dispatcher.c to keep
 *        the dispatch hot path under the mandatory file-size threshold
 *        (AGENTS.md: C files must split past 500 lines).
 */
#include "services/ai/tools/dispatcher_internal.h"

#include <string.h>

static bool
is_error_meta_key(const char* k)
{
    if (!k) {
        return false;
    }
    return strcmp(k, "error") == 0 || strcmp(k, "reason") == 0 || strcmp(k, "code") == 0 ||
           strcmp(k, "note") == 0 || strcmp(k, "message") == 0 ||
           strcmp(k, "confirmation_required") == 0 || strcmp(k, "requires_confirmation") == 0 ||
           strcmp(k, "draft_id") == 0;
}

bool
ai_tool_result_is_error(const char* result_json)
{
    if (!result_json || !result_json[0]) {
        return true;
    }
    csilk_json_t* parsed = csilk_json_parse(result_json);
    if (!parsed) {
        return false;
    }
    bool is_err = false;
    if (csilk_json_is_object(parsed)) {
        const csilk_json_t* err_v = csilk_json_get(parsed, "error");
        if (err_v && !csilk_json_is_null(err_v) &&
            !(csilk_json_is_bool(err_v) && !csilk_json_bool_value(err_v))) {
            is_err = true;
        }
    }
    csilk_json_free(parsed);
    return is_err;
}

bool
ai_tool_result_is_pure_error(const char* result_json)
{
    if (!result_json || !result_json[0]) {
        return true;
    }
    csilk_json_t* parsed = csilk_json_parse(result_json);
    if (!parsed) {
        return false;
    }
    bool pure = false;
    if (csilk_json_is_object(parsed)) {
        const csilk_json_t* err_v = csilk_json_get(parsed, "error");
        if (err_v && !csilk_json_is_null(err_v) &&
            !(csilk_json_is_bool(err_v) && !csilk_json_bool_value(err_v))) {
            pure = true;
            size_t n = csilk_json_object_size(parsed);
            for (size_t i = 0; i < n; i++) {
                if (!is_error_meta_key(csilk_json_object_key(parsed, i))) {
                    pure = false;
                    break;
                }
            }
        }
    }
    csilk_json_free(parsed);
    return pure;
}