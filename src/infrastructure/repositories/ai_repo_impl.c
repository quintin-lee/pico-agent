/**
 * @file ai_repo_impl.c
 * @brief AI domain repository implementation (pico-agent compact edition: only generic capabilities related to AI session/message draft execution markers)
 */

#include "infrastructure/repositories/ai_repo_impl.h"
#include "common/db.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char*
ai_repo_strnstr(const char* haystack, size_t len, const char* needle)
{
    if (!haystack || !needle || !needle[0]) {
        return NULL;
    }
    size_t nlen = strlen(needle);
    if (nlen == 0 || nlen > len) {
        return NULL;
    }
    for (size_t i = 0; i <= len - nlen; i++) {
        if (haystack[i] == needle[0] && memcmp(haystack + i, needle, nlen) == 0) {
            return haystack + i;
        }
    }
    return NULL;
}

static char*
ai_repo_mark_content_executed(const char* content, const char* draft_token)
{
    if (!content || !content[0] || !draft_token || !draft_token[0]) {
        return NULL;
    }
    const char* tok_pos = strstr(content, draft_token);
    if (!tok_pos) {
        return NULL;
    }

    size_t      total_len = strlen(content);
    const char* slice_start = content;
    const char* slice_end = content + total_len;
    const char* scan = content;
    while (scan < content + total_len) {
        const char* open = strstr(scan, "```");
        if (!open || open > tok_pos) {
            break;
        }
        const char* close = strstr(open + 3, "```");
        if (!close || close > tok_pos) {
            slice_start = open;
            slice_end = close ? close : (content + total_len);
            break;
        }
        scan = close + 3;
    }

    size_t slice_len = (size_t)(slice_end - slice_start);
    if (ai_repo_strnstr(slice_start, slice_len, "\"status\":\"executed\"") ||
        ai_repo_strnstr(slice_start, slice_len, "\"status\": \"executed\"")) {
        return NULL;
    }

    const char*              target = NULL;
    const char*              replacement = NULL;
    const char*              match = NULL;
    static const char* const k_pairs[][2] = {
        {"\"status\": \"pending\"",  "\"status\": \"executed\""},
        {"\"status\":\"pending\"",   "\"status\":\"executed\""},
        {"\"status\": \"proposed\"", "\"status\": \"executed\""},
        {"\"status\":\"proposed\"",  "\"status\":\"executed\""},
        {"\"action_type\"",          "\"status\":\"executed\",\"action_type\""},
    };
    for (size_t i = 0; i < sizeof(k_pairs) / sizeof(k_pairs[0]); i++) {
        match = ai_repo_strnstr(slice_start, slice_len, k_pairs[i][0]);
        if (match) {
            target = k_pairs[i][0];
            replacement = k_pairs[i][1];
            break;
        }
    }
    if (!match || !target || !replacement) {
        return NULL;
    }

    size_t prefix_len = (size_t)(match - content);
    size_t tlen = strlen(target);
    size_t rlen = strlen(replacement);
    size_t suffix_len = total_len - prefix_len - tlen;
    char*  out = (char*)malloc(prefix_len + rlen + suffix_len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, content, prefix_len);
    memcpy(out + prefix_len, replacement, rlen);
    memcpy(out + prefix_len + rlen, match + tlen, suffix_len);
    out[prefix_len + rlen + suffix_len] = '\0';
    return out;
}

static csilk_json_t*
ai_repo_object_set_string_clone(const csilk_json_t* obj, const char* key, const char* value)
{
    if (!obj || !csilk_json_is_object(obj) || !key) {
        return NULL;
    }
    csilk_json_t* out = csilk_json_object();
    if (!out) {
        return NULL;
    }
    size_t n = csilk_json_object_size(obj);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(obj, i);
        if (!k || strcmp(k, key) == 0) {
            continue;
        }
        csilk_json_t* v = csilk_json_object_val(obj, i);
        if (v) {
            csilk_json_add_object(out, k, csilk_json_copy(v));
        }
    }
    csilk_json_add_string(out, key, value ? value : "");
    return out;
}

static char*
ai_repo_mark_tool_calls_executed(const char* tool_calls, const char* draft_token)
{
    if (!tool_calls || !tool_calls[0] || !draft_token || !draft_token[0]) {
        return NULL;
    }
    if (!strstr(tool_calls, draft_token)) {
        return NULL;
    }

    csilk_json_t* arr = csilk_json_parse(tool_calls);
    if (arr && csilk_json_is_array(arr)) {
        csilk_json_t* new_arr = csilk_json_array();
        bool          updated = false;
        size_t        n = csilk_json_array_size(arr);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* el = csilk_json_array_get(arr, i);
            const char*         res_str = el ? csilk_json_get_string(el, "result") : NULL;
            if (res_str && strstr(res_str, draft_token)) {
                csilk_json_t* res_obj = csilk_json_parse(res_str);
                if (res_obj && csilk_json_is_object(res_obj)) {
                    const char* st = csilk_json_get_string(res_obj, "status");
                    if (!st || strcmp(st, "executed") != 0) {
                        csilk_json_t* new_res =
                            ai_repo_object_set_string_clone(res_obj, "status", "executed");
                        char* new_res_str = new_res ? csilk_json_serialize(new_res, NULL) : NULL;
                        csilk_json_free(new_res);
                        csilk_json_t* new_el =
                            new_res_str ? ai_repo_object_set_string_clone(el, "result", new_res_str)
                                        : NULL;
                        free(new_res_str);
                        if (new_el) {
                            csilk_json_array_append(new_arr, new_el);
                            updated = true;
                            csilk_json_free(res_obj);
                            continue;
                        }
                    }
                    csilk_json_free(res_obj);
                }
            }
            if (el) {
                csilk_json_array_append(new_arr, csilk_json_copy(el));
            }
        }
        char* out = updated ? csilk_json_serialize(new_arr, NULL) : NULL;
        csilk_json_free(new_arr);
        csilk_json_free(arr);
        return out;
    }
    if (arr) {
        csilk_json_free(arr);
    }
    return NULL;
}

int
mf_ai_repo_mark_draft_executed(csilk_db_pool_t* pool, int64_t user_id, const char* draft_token)
{
    if (!pool || user_id <= 0 || !draft_token || !draft_token[0]) {
        return -1;
    }

    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%%%s%%", draft_token);

    csilk_json_t* rows = csilk_db_query_param_json_typed(
        pool,
        "SELECT id, content, tool_calls FROM ai_messages "
        "WHERE session_id IN (SELECT id FROM ai_sessions WHERE user_id = ?) "
        "  AND (content LIKE ? OR tool_calls LIKE ?) "
        "ORDER BY id DESC LIMIT 1",
        (const csilk_db_param_t[]){db_param_i64(user_id),
                                   db_param_text(pattern),
                                   db_param_text(pattern),
                                   csilk_db_params_end()});

    if (!rows || !csilk_json_is_array(rows) || csilk_json_array_size(rows) == 0) {
        if (rows) {
            csilk_json_free(rows);
        }
        return 0;
    }

    const csilk_json_t* row = csilk_json_array_get(rows, 0);
    int64_t             msg_id = db_get_int(row, "id");
    const char*         content = csilk_json_get_string(row, "content");
    const char*         tool_calls = csilk_json_get_string(row, "tool_calls");

    if (msg_id > 0) {
        char* new_content = ai_repo_mark_content_executed(content, draft_token);
        char* new_tool_calls = ai_repo_mark_tool_calls_executed(tool_calls, draft_token);

        if (new_content || new_tool_calls) {
            char mid_str[32];
            snprintf(mid_str, sizeof(mid_str), "%lld", (long long)msg_id);
            const char* final_content = new_content ? new_content : (content ? content : "");
            const char* final_tc = new_tool_calls ? new_tool_calls : (tool_calls ? tool_calls : "");

            csilk_db_exec_param(pool,
                                "UPDATE ai_messages SET content = ?, tool_calls = ? WHERE id = ?",
                                (const char*[]){final_content, final_tc, mid_str, NULL});
        }
        if (new_content) {
            free(new_content);
        }
        if (new_tool_calls) {
            free(new_tool_calls);
        }
    }
    csilk_json_free(rows);
    return 0;
}
