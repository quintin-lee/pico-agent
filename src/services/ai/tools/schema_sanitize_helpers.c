/**
 * @file schema_sanitize_helpers.c
 * @brief Schema tree merging and projection helpers used by schema_sanitize.c.
 */
#include "services/ai/tools/schema_sanitize_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool
ai_schema_ss_put(csilk_json_t* obj, const char* key, csilk_json_t* item)
{
    if (!obj || !key || !item) {
        if (item) {
            csilk_json_free(item);
        }
        return false;
    }
    if (!csilk_json_replace_object(obj, key, item)) {
        csilk_json_free(item);
        return false;
    }
    return true;
}

bool
ai_schema_ss_put_str(csilk_json_t* obj, const char* key, const char* value)
{
    return ai_schema_ss_put(obj, key, csilk_json_string_new(value ? value : ""));
}

csilk_json_t*
ai_schema_ss_ensure_object(csilk_json_t* out, const char* key)
{
    csilk_json_t* obj = csilk_json_get_object(out, key);
    if (obj) {
        return obj;
    }
    if (!ai_schema_ss_put(out, key, csilk_json_object())) {
        return NULL;
    }
    return csilk_json_get_object(out, key);
}

csilk_json_t*
ai_schema_ss_ensure_array(csilk_json_t* out, const char* key)
{
    csilk_json_t* arr = csilk_json_get_array(out, key);
    if (arr) {
        return arr;
    }
    if (!ai_schema_ss_put(out, key, csilk_json_array())) {
        return NULL;
    }
    return csilk_json_get_array(out, key);
}

bool
ai_schema_ss_array_append(csilk_json_t* arr, csilk_json_t* item)
{
    if (!arr || !item) {
        if (item) {
            csilk_json_free(item);
        }
        return false;
    }
    if (!csilk_json_array_append(arr, item)) {
        csilk_json_free(item);
        return false;
    }
    return true;
}

void
ai_schema_ss_append_unique(csilk_json_t* arr, const char* s)
{
    if (!arr || !s || !s[0]) {
        return;
    }
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n; i++) {
        const char* cur = csilk_json_string_value(csilk_json_array_get(arr, i));
        if (cur && strcmp(cur, s) == 0) {
            return;
        }
    }
    ai_schema_ss_array_append(arr, csilk_json_string_new(s));
}

void
ai_schema_ss_merge_properties_input(ai_schema_ss_ctx_t* ctx,
                                    csilk_json_t* out,
                                    const csilk_json_t* props,
                                    int depth)
{
    if (!out || !props || !csilk_json_is_object(props)) {
        return;
    }
    csilk_json_t* out_props = ai_schema_ss_ensure_object(out, "properties");
    if (!out_props) {
        return;
    }
    size_t n = csilk_json_object_size(props);
    for (size_t i = 0; i < n; i++) {
        const char*         key = csilk_json_object_key(props, i);
        const csilk_json_t* val = csilk_json_object_val(props, i);
        if (!key || !key[0] || !val || ai_schema_ss_is_sensitive_param(key)) {
            continue;
        }
        csilk_json_t* sv = ai_schema_ss_schema(ctx, val, depth + 1);
        if (sv) {
            ai_schema_ss_put(out_props, key, sv);
        }
    }
}

void
ai_schema_ss_merge_required_input(csilk_json_t* out, const csilk_json_t* req)
{
    if (!out || !req || !csilk_json_is_array(req)) {
        return;
    }
    csilk_json_t* out_req = ai_schema_ss_ensure_array(out, "required");
    if (!out_req) {
        return;
    }
    size_t n = csilk_json_array_size(req);
    for (size_t i = 0; i < n; i++) {
        const char* s = csilk_json_string_value(csilk_json_array_get(req, i));
        if (s && s[0] && !ai_schema_ss_is_sensitive_param(s)) {
            ai_schema_ss_append_unique(out_req, s);
        }
    }
}

void
ai_schema_ss_merge_into(ai_schema_ss_ctx_t* ctx,
                        csilk_json_t* out,
                        const csilk_json_t* branch,
                        bool override_existing)
{
    (void)ctx;
    if (!out || !branch || !csilk_json_is_object(branch)) {
        return;
    }
    size_t n = csilk_json_object_size(branch);
    for (size_t i = 0; i < n; i++) {
        const char*         key = csilk_json_object_key(branch, i);
        const csilk_json_t* val = csilk_json_object_val(branch, i);
        if (!key || !val) {
            continue;
        }
        if (strcmp(key, "properties") == 0 && csilk_json_is_object(val)) {
            csilk_json_t* out_props = ai_schema_ss_ensure_object(out, "properties");
            if (!out_props) {
                continue;
            }
            size_t pn = csilk_json_object_size(val);
            for (size_t j = 0; j < pn; j++) {
                const char*         pk = csilk_json_object_key(val, j);
                const csilk_json_t* pv = csilk_json_object_val(val, j);
                if (!pk || !pk[0] || !pv) {
                    continue;
                }
                csilk_json_t* cp = csilk_json_copy(pv);
                if (cp) {
                    ai_schema_ss_put(out_props, pk, cp);
                }
            }
        } else if (strcmp(key, "required") == 0 && csilk_json_is_array(val)) {
            ai_schema_ss_merge_required_input(out, val);
        } else {
            if (!override_existing && csilk_json_get(out, key) != NULL) {
                continue;
            }
            csilk_json_t* cp = csilk_json_copy(val);
            if (cp) {
                ai_schema_ss_put(out, key, cp);
            }
        }
    }
}

void
ai_schema_ss_apply_type(csilk_json_t* out, const csilk_json_t* t)
{
    if (!out || !t) {
        return;
    }
    if (csilk_json_is_string(t)) {
        const char* s = csilk_json_string_value(t);
        if (s && s[0]) {
            ai_schema_ss_put_str(out, "type", s);
        }
        return;
    }
    if (!csilk_json_is_array(t)) {
        return;
    }
    csilk_json_t* types = csilk_json_array();
    if (!types) {
        return;
    }
    size_t n = csilk_json_array_size(t);
    for (size_t i = 0; i < n; i++) {
        const char* s = csilk_json_string_value(csilk_json_array_get(t, i));
        if (!s || !s[0] || strcmp(s, "null") == 0) {
            continue;
        }
        ai_schema_ss_append_unique(types, s);
    }
    size_t cnt = csilk_json_array_size(types);
    if (cnt == 1) {
        const char* only = csilk_json_string_value(csilk_json_array_get(types, 0));
        char        buf[64];
        snprintf(buf, sizeof(buf), "%s", only ? only : "string");
        csilk_json_free(types);
        ai_schema_ss_put_str(out, "type", buf);
    } else if (cnt > 1) {
        ai_schema_ss_put(out, "type", types);
    } else {
        csilk_json_free(types);
        ai_schema_ss_put_str(out, "type", "null");
    }
}

void
ai_schema_ss_apply_union(ai_schema_ss_ctx_t* ctx,
                         csilk_json_t* out,
                         const csilk_json_t* arr,
                         const char* key,
                         int depth)
{
    if (!arr || !csilk_json_is_array(arr)) {
        return;
    }
    csilk_json_t* kept = csilk_json_array();
    if (!kept) {
        return;
    }
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* b = csilk_json_array_get(arr, i);
        if (!b || ai_schema_ss_branch_is_null(b) ||
            ai_schema_ss_branch_is_external_ref_only(b)) {
            continue;
        }
        csilk_json_t* sb = ai_schema_ss_schema(ctx, b, depth + 1);
        if (sb) {
            ai_schema_ss_array_append(kept, sb);
        }
    }
    size_t cnt = csilk_json_array_size(kept);
    if (cnt == 0) {
        csilk_json_free(kept);
        if (!csilk_json_get(out, "type")) {
            ai_schema_ss_put_str(out, "type", "null");
        }
    } else if (cnt == 1) {
        ai_schema_ss_merge_into(ctx, out, csilk_json_array_get(kept, 0), false);
        csilk_json_free(kept);
    } else {
        ai_schema_ss_put(out, key, kept);
    }
}

csilk_json_t*
ai_schema_ss_sanitize_array_items(ai_schema_ss_ctx_t* ctx,
                                  const csilk_json_t* items,
                                  int depth)
{
    if (!items) {
        return NULL;
    }
    if (csilk_json_is_array(items)) {
        csilk_json_t* arr = csilk_json_array();
        if (!arr) {
            return NULL;
        }
        size_t n = csilk_json_array_size(items);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* item = csilk_json_array_get(items, i);
            csilk_json_t* sv = NULL;
            if (csilk_json_is_object(item) || csilk_json_is_bool(item)) {
                sv = ai_schema_ss_schema(ctx, item, depth + 1);
            } else {
                sv = csilk_json_copy(item);
            }
            if (sv) {
                ai_schema_ss_array_append(arr, sv);
            }
        }
        return arr;
    }
    if (csilk_json_is_object(items)) {
        return ai_schema_ss_schema(ctx, items, depth + 1);
    }
    if (csilk_json_is_bool(items)) {
        return csilk_json_copy(items);
    }
    return NULL;
}

void
ai_schema_ss_apply_pattern_properties(ai_schema_ss_ctx_t* ctx,
                                      csilk_json_t* out,
                                      const csilk_json_t* pp,
                                      int depth)
{
    if (!out || !pp || !csilk_json_is_object(pp)) {
        return;
    }
    csilk_json_t* dst = csilk_json_object();
    if (!dst) {
        return;
    }
    size_t n = csilk_json_object_size(pp);
    for (size_t i = 0; i < n; i++) {
        const char*         pat = csilk_json_object_key(pp, i);
        const csilk_json_t* val = csilk_json_object_val(pp, i);
        if (!pat || !val) {
            continue;
        }
        csilk_json_t* sv = (csilk_json_is_object(val) || csilk_json_is_bool(val))
                               ? ai_schema_ss_schema(ctx, val, depth + 1)
                               : csilk_json_copy(val);
        if (sv) {
            ai_schema_ss_put(dst, pat, sv);
        }
    }
    ai_schema_ss_put(out, "patternProperties", dst);
}
