#pragma once

/**
 * @file response.h
 * @brief HTTP JSON response and pagination helpers (delegating to csilk core).
 *
 * Provides standardized JSON response formatting {code, message, data} and
 * pagination query parameter extraction. Delegates to csilk's downstreamed
 * response envelope subsystem while preserving pico-agent's legacy conventions
 * (HTTP 200 with business code envelope, and "list" pagination array key).
 */

#include "csilk/csilk.h"
#include "csilk/core/ctx/response.h"
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

/**
 * @brief Construct and return standard success JSON response (code: 0).
 *
 * Response format: {"code": 0, "message": "ok", "data": <data>}.
 * Takes ownership of data node.
 *
 * @param[in,out] c    HTTP request context.
 * @param[in]     data Business JSON payload node (transfers ownership).
 */
static inline void
respond_ok(csilk_ctx_t* c, csilk_json_t* data)
{
    csilk_respond_ok(c, data);
}

/**
 * @brief Construct and return success response without data (code: 0, data: null).
 *
 * @param[in,out] c HTTP request context.
 */
static inline void
respond_ok_null(csilk_ctx_t* c)
{
    csilk_respond_ok_null(c);
}

/**
 * @brief Map pico-agent business/HTTP status code to a stable semantic error_key.
 */
static inline const char*
mf_default_error_key_for_code(int code)
{
    switch (code) {
    case 1001:
    case 401:
        return "unauthorized";
    case 1002:
    case 400:
        return "bad_request";
    case 1003:
    case 404:
        return "not_found";
    case 1004:
    case 409:
        return "conflict";
    case 1010:
        return "crypto_key_expired";
    case 1011:
        return "crypto_replay_detected";
    case 1012:
        return "crypto_encryption_required";
    case 1013:
        return "crypto_decrypt_failed";
    case 2001:
    case 403:
        return "forbidden";
    case 429:
        return "rate_limited";
    default:
        return "internal_error";
    }
}

/**
 * @brief Construct and return JSON error response with custom business code and semantic error_key.
 *
 * Preserves legacy {"code": <code>, "message": <msg>} while adding "error_key"
 * so clients can render localized error messages.
 */
static inline void
respond_error_key(csilk_ctx_t* c, int code, const char* error_key, const char* msg)
{
    if (!c) {
        return;
    }
    const char* key =
        (error_key && error_key[0]) ? error_key : mf_default_error_key_for_code(code);
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_int(root, "code", code);
    csilk_json_add_string(root, "error_key", key);
    csilk_json_add_string(root, "message", msg ? msg : "error");
    csilk_json(c, CSILK_STATUS_OK, root);
}

/**
 * @brief Construct and return JSON response with custom business code.
 *
 * pico-agent legacy convention: returns HTTP 200 with {"code": <code>, "error_key": <key>, "message": <msg>}.
 *
 * @param[in,out] c    HTTP request context.
 * @param[in]     code Custom business status code (e.g., 1001, 1002, 1003, 1004).
 * @param[in]     msg  Error description message.
 */
static inline void
respond_error(csilk_ctx_t* c, int code, const char* msg)
{
    respond_error_key(c, code, NULL, msg);
}

/**
 * @brief Construct and return error response with semantic error_key and payload data.
 */
static inline void
respond_error_key_data(
    csilk_ctx_t* c, int code, const char* error_key, const char* msg, csilk_json_t* data)
{
    if (!c) {
        if (data) {
            csilk_json_free(data);
        }
        return;
    }
    const char* key =
        (error_key && error_key[0]) ? error_key : mf_default_error_key_for_code(code);
    csilk_json_t* root = csilk_json_object();
    csilk_json_add_int(root, "code", code);
    csilk_json_add_string(root, "error_key", key);
    csilk_json_add_string(root, "message", msg ? msg : "error");
    csilk_json_add_object(root, "data", data ? data : csilk_json_null());
    csilk_json(c, CSILK_STATUS_OK, root);
}

/**
 * @brief Construct and return error response with payload data (code, error_key, message, data).
 *
 * @param[in,out] c    HTTP request context.
 * @param[in]     code Custom business status code (e.g., 1001, 1002, 1003, 1004).
 * @param[in]     msg  Error description message.
 * @param[in]     data JSON payload data (ownership transferred to response; freed on exit).
 */
static inline void
respond_error_data(csilk_ctx_t* c, int code, const char* msg, csilk_json_t* data)
{
    respond_error_key_data(c, code, NULL, msg, data);
}

/**
 * @brief Construct and return unauthorized error response (code: 1001, "Unauthorized").
 *
 * @param[in,out] c HTTP request context.
 */
static inline void
respond_unauthorized(csilk_ctx_t* c)
{
    respond_error(c, 1001, "Unauthorized");
}

/**
 * @brief Construct and return bad request parameter error response (code: 1002).
 *
 * @param[in,out] c   HTTP request context.
 * @param[in]     msg Error description (defaults to "Invalid parameter" if NULL).
 */
static inline void
respond_bad_request(csilk_ctx_t* c, const char* msg)
{
    respond_error(c, 1002, msg ? msg : "Invalid parameter");
}

/**
 * @brief Construct and return not found error response (code: 1003, "Resource not found").
 *
 * @param[in,out] c HTTP request context.
 */
static inline void
respond_not_found(csilk_ctx_t* c)
{
    respond_error(c, 1003, "Resource not found");
}

/**
 * @brief Construct and return conflict error response (code: 1004).
 *
 * @param[in,out] c   HTTP request context.
 * @param[in]     msg Error description (defaults to "Resource already exists" if NULL).
 */
static inline void
respond_conflict(csilk_ctx_t* c, const char* msg)
{
    respond_error(c, 1004, msg ? msg : "Resource already exists");
}

/**
 * @brief Construct and return forbidden error response (code: 2001).
 *
 * @param[in,out] c   HTTP request context.
 * @param[in]     msg Error description (defaults to "Operation forbidden" if NULL).
 */
static inline void
respond_forbidden(csilk_ctx_t* c, const char* msg)
{
    respond_error(c, 2001, msg ? msg : "Operation forbidden");
}

/**
 * @brief Strictly parse integer query parameter with strtoll and bounds check.
 *
 * @param[in] s    Query string to parse.
 * @param[in] dflt Fallback default value on failure or overflow.
 * @return Parsed integer or dflt.
 */
static inline int64_t
parse_query_int_strict(const char* s, int64_t dflt)
{
    if (!s || *s == '\0') {
        return dflt;
    }
    errno = 0;
    char*     end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || end == s) {
        return dflt;
    }
    if (*end != '\0') {
        if (*end == '.') {
            const char* p = end + 1;
            if (*p == '\0') {
                return dflt;
            }
            while (*p == '0') {
                p++;
            }
            if (*p != '\0') {
                return dflt;
            }
        } else {
            return dflt;
        }
    }
    return (int64_t)v;
}

/**
 * @brief Parse pagination parameters (page, page_size) from HTTP query string.
 *
 * Default rules:
 *   - page defaults to 1, clamped to >= 1.
 *   - page_size defaults to 20, clamped to [1, 500].
 *
 * @param[in,out] c         HTTP request context.
 * @param[out]    page      Parsed page number output pointer.
 * @param[out]    page_size Parsed page size output pointer.
 */
static inline void
parse_page_params(csilk_ctx_t* c, int64_t* page, int64_t* page_size)
{
    csilk_parse_pagination(c, page, page_size, 20, 500);
}

/**
 * @brief Construct and return paginated list success response.
 *
 * Preserves the "list" array key expected by pico-agent's Vue 3 frontend:
 *   {
 *     "code": 0,
 *     "message": "ok",
 *     "data": {
 *       "list": [...],
 *       "total": <total>,
 *       "page": <page>,
 *       "page_size": <page_size>
 *     }
 *   }
 *
 * @param[in,out] c         HTTP request context.
 * @param[in]     list      List items JSON array (transfers ownership).
 * @param[in]     total     Total record count.
 * @param[in]     page      Current page number.
 * @param[in]     page_size Page size.
 */
static inline void
respond_page_ok(csilk_ctx_t* c, csilk_json_t* list, int64_t total, int64_t page, int64_t page_size)
{
    csilk_respond_page_ex(c, "list", list, total, page, page_size);
}
