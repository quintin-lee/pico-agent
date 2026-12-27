#pragma once
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AI_SCHEMA_SS_MAX_DEPTH 24
#define AI_SCHEMA_SS_MAX_NODES 12000

typedef struct {
    const csilk_json_t* root;
    const csilk_json_t* stack[AI_SCHEMA_SS_MAX_DEPTH + 2];
    int                 stack_n;
    int                 nodes;
} ai_schema_ss_ctx_t;

/** Case-insensitive check for property names that look like leaked HTTP auth headers. */
bool ai_schema_ss_is_sensitive_param(const char* key);

/** Resolve an internal JSON Pointer `$ref` (`#`, `#/a/b`); NULL for external/invalid refs. */
const csilk_json_t* ai_schema_ss_resolve_ref(const csilk_json_t* root, const char* ref);

/** True when a schema branch is null-only (type:null / const:null / enum:[null]). */
bool ai_schema_ss_branch_is_null(const csilk_json_t* branch);

/** True when a branch is only an external `$ref` (plus optional description/title). */
bool ai_schema_ss_branch_is_external_ref_only(const csilk_json_t* branch);

/** Collapse whitespace to single spaces and truncate to max_len (with "..."). */
void ai_schema_ss_clean_text(const char* src, size_t max_len, char* out, size_t out_sz);

/** Shared JSON construction helpers (implemented in schema_sanitize_helpers.c). */
bool ai_schema_ss_put(csilk_json_t* obj, const char* key, csilk_json_t* item);
bool ai_schema_ss_put_str(csilk_json_t* obj, const char* key, const char* value);
csilk_json_t* ai_schema_ss_ensure_object(csilk_json_t* out, const char* key);
csilk_json_t* ai_schema_ss_ensure_array(csilk_json_t* out, const char* key);
bool ai_schema_ss_array_append(csilk_json_t* arr, csilk_json_t* item);
void ai_schema_ss_append_unique(csilk_json_t* arr, const char* s);

csilk_json_t* ai_schema_ss_schema(ai_schema_ss_ctx_t* ctx, const csilk_json_t* node, int depth);
void ai_schema_ss_merge_into(ai_schema_ss_ctx_t* ctx,
                             csilk_json_t* out,
                             const csilk_json_t* branch,
                             bool override_existing);
void ai_schema_ss_merge_properties_input(ai_schema_ss_ctx_t* ctx,
                                         csilk_json_t* out,
                                         const csilk_json_t* props,
                                         int depth);
void ai_schema_ss_merge_required_input(csilk_json_t* out, const csilk_json_t* req);
void ai_schema_ss_apply_type(csilk_json_t* out, const csilk_json_t* t);
void ai_schema_ss_apply_union(ai_schema_ss_ctx_t* ctx,
                              csilk_json_t* out,
                              const csilk_json_t* arr,
                              const char* key,
                              int depth);
csilk_json_t* ai_schema_ss_sanitize_array_items(ai_schema_ss_ctx_t* ctx,
                                                const csilk_json_t* items,
                                                int depth);
void ai_schema_ss_apply_pattern_properties(ai_schema_ss_ctx_t* ctx,
                                           csilk_json_t* out,
                                           const csilk_json_t* pp,
                                           int depth);

#ifdef __cplusplus
}
#endif
