/**
 * @file schema_sanitize.c
 * @brief Sanitize MCP/remote tool JSON Schemas into a provider-friendly shape
 *        without discarding the whole schema when one branch is unsupported.
 */
#include "services/ai/tools/schema_sanitize.h"
#include "services/ai/tools/schema_sanitize_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SS_MAX_INPUT_BYTES (256u * 1024u)
#define SS_MAX_DESC 2048
#define SS_MAX_TITLE 256

static bool
ss_skip_key(const char* key)
{
    if (!key) {
        return true;
    }
    static const char* const k_skip[] = {
        "$ref",         "allOf",        "anyOf",       "oneOf",        "$defs",
        "definitions",  "$schema",      "$id",         "$comment",     "$anchor",
        "$dynamicRef",  "$dynamicAnchor", "$vocabulary",
    };
    for (size_t i = 0; i < sizeof(k_skip) / sizeof(k_skip[0]); i++) {
        if (strcmp(key, k_skip[i]) == 0) {
            return true;
        }
    }
    return false;
}

csilk_json_t*
ai_schema_ss_schema(ai_schema_ss_ctx_t* ctx, const csilk_json_t* node, int depth)
{
    csilk_json_t* out = csilk_json_object();
    if (!out || !ctx || !node) {
        return out;
    }
    if (!csilk_json_is_object(node) || depth > AI_SCHEMA_SS_MAX_DEPTH ||
        ctx->nodes >= AI_SCHEMA_SS_MAX_NODES) {
        return out;
    }
    ctx->nodes++;

    const char* ref = csilk_json_get_string(node, "$ref");
    if (ref && ref[0] == '#') {
        const csilk_json_t* target = ai_schema_ss_resolve_ref(ctx->root, ref);
        if (target && csilk_json_is_object(target)) {
            bool cyclic = false;
            for (int i = 0; i < ctx->stack_n; i++) {
                if (ctx->stack[i] == target) {
                    cyclic = true;
                    break;
                }
            }
            if (!cyclic && ctx->stack_n < (int)(sizeof(ctx->stack) / sizeof(ctx->stack[0]))) {
                ctx->stack[ctx->stack_n++] = target;
                csilk_json_t* base = ai_schema_ss_schema(ctx, target, depth + 1);
                ctx->stack_n--;
                if (base) {
                    ai_schema_ss_merge_into(ctx, out, base, false);
                    csilk_json_free(base);
                }
            }
        }
    }

    const csilk_json_t* all = csilk_json_get_array(node, "allOf");
    if (all) {
        size_t n = csilk_json_array_size(all);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* b = csilk_json_array_get(all, i);
            csilk_json_t* sb = ai_schema_ss_schema(ctx, b, depth + 1);
            if (sb) {
                ai_schema_ss_merge_into(ctx, out, sb, false);
                csilk_json_free(sb);
            }
        }
    }

    static const char* const k_unions[] = {"anyOf", "oneOf"};
    for (size_t u = 0; u < sizeof(k_unions) / sizeof(k_unions[0]); u++) {
        const csilk_json_t* arr = csilk_json_get_array(node, k_unions[u]);
        if (arr) {
            ai_schema_ss_apply_union(ctx, out, arr, k_unions[u], depth);
        }
    }

    size_t nkeys = csilk_json_object_size(node);
    for (size_t i = 0; i < nkeys; i++) {
        const char*         key = csilk_json_object_key(node, i);
        const csilk_json_t* val = csilk_json_object_val(node, i);
        if (!key || !val || ss_skip_key(key)) {
            continue;
        }
        if (strcmp(key, "properties") == 0) {
            ai_schema_ss_merge_properties_input(ctx, out, val, depth);
        } else if (strcmp(key, "required") == 0) {
            ai_schema_ss_merge_required_input(out, val);
        } else if (strcmp(key, "type") == 0) {
            ai_schema_ss_apply_type(out, val);
        } else if (strcmp(key, "description") == 0) {
            const char* s = csilk_json_string_value(val);
            if (s) {
                char cleaned[SS_MAX_DESC + 4];
                ai_schema_ss_clean_text(s, SS_MAX_DESC, cleaned, sizeof(cleaned));
                ai_schema_ss_put_str(out, "description", cleaned);
            }
        } else if (strcmp(key, "title") == 0) {
            const char* s = csilk_json_string_value(val);
            if (s) {
                char cleaned[SS_MAX_TITLE + 4];
                ai_schema_ss_clean_text(s, SS_MAX_TITLE, cleaned, sizeof(cleaned));
                ai_schema_ss_put_str(out, "title", cleaned);
            }
        } else if (strcmp(key, "additionalProperties") == 0) {
            if (csilk_json_is_bool(val)) {
                if (!csilk_json_bool_value(val)) {
                    ai_schema_ss_put(out, key, csilk_json_bool(false));
                }
            } else if (csilk_json_is_object(val)) {
                csilk_json_t* sv = ai_schema_ss_schema(ctx, val, depth + 1);
                if (sv) {
                    ai_schema_ss_put(out, key, sv);
                }
            }
        } else if (strcmp(key, "items") == 0) {
            csilk_json_t* sv = ai_schema_ss_sanitize_array_items(ctx, val, depth);
            if (sv) {
                ai_schema_ss_put(out, key, sv);
            }
        } else if (strcmp(key, "patternProperties") == 0) {
            ai_schema_ss_apply_pattern_properties(ctx, out, val, depth);
        } else if (strcmp(key, "not") == 0 || strcmp(key, "if") == 0 ||
                   strcmp(key, "then") == 0 || strcmp(key, "else") == 0 ||
                   strcmp(key, "contains") == 0 || strcmp(key, "propertyNames") == 0) {
            if (csilk_json_is_object(val)) {
                csilk_json_t* sv = ai_schema_ss_schema(ctx, val, depth + 1);
                if (sv) {
                    ai_schema_ss_put(out, key, sv);
                }
            }
        } else {
            csilk_json_t* cp = csilk_json_copy(val);
            if (cp) {
                ai_schema_ss_put(out, key, cp);
            }
        }
    }
    return out;
}

csilk_json_t*
ai_schema_sanitize(const csilk_json_t* schema)
{
    if (!schema || !csilk_json_is_object(schema)) {
        return csilk_json_object();
    }
    ai_schema_ss_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.root = schema;
    csilk_json_t* out = ai_schema_ss_schema(&ctx, schema, 0);
    if (!out) {
        return csilk_json_object();
    }
    if (!csilk_json_get(out, "type") && csilk_json_get(out, "properties")) {
        ai_schema_ss_put_str(out, "type", "object");
    }
    return out;
}

csilk_json_t*
ai_schema_sanitize_json(const char* schema_json)
{
    if (!schema_json || !schema_json[0]) {
        return csilk_json_object();
    }
    if (strnlen(schema_json, SS_MAX_INPUT_BYTES + 1) > SS_MAX_INPUT_BYTES) {
        return csilk_json_object();
    }
    csilk_json_t* root = csilk_json_parse(schema_json);
    if (!root) {
        return csilk_json_object();
    }
    csilk_json_t* out = ai_schema_sanitize(root);
    csilk_json_free(root);
    return out ? out : csilk_json_object();
}
