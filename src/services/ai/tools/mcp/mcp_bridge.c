/**
 * @file mcp_bridge.c
 * @brief MCP remote tool bridge layer implementation - M2
 *
 * Three entry points:
 *  1. mcp_bridge_merge_tools: merges built-in tools + the current user's enabled MCP cached tools into
 *     one heap-allocated csilk_ai_tool_t* array (fed to the LLM at loop.c step4).
 *  2. mcp_bridge_dispatch: dispatcher's routing target for "mcp__<id>__<tool>" (compatible with legacy
 *     "mcp:<id>:<tool>") prefixes, performing full R-MCP policy + remote call + audit.
 *  3. mcp_bridge_refresh_server: controller /test + /refresh implementation,
 *     initialize + tools/list writing back cache + discovered_at.
 */

#include "services/ai/tools/mcp/mcp_bridge.h"

#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/mcp/mcp_client.h"
#include "services/ai/tools/mcp/mcp_config.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"
#include "services/ai/tools/registry.h"
#include "services/ai/policy/policy.h"
#include "services/ai/policy/risk.h"
#include "services/ai/policy/permission.h"
#include "services/ai/policy/audit.h"
#include "services/ai/policy/rate_limit.h"
#include "domain/auth/repository.h"
#include "common/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* Max length of a single remote tool description (aligned with entity description[512], truncated to 511) */
#define MF_MCP_TOOL_DESC_MAX 512

/* Max length of a remote input_schema (aligned with entity input_schema[16384]) */
#define MF_MCP_TOOL_SCHEMA_MAX 16384

/* ================================================================== */
/* MCP-specific rate limiter (design section 5 rate_limited / section 9 PICO_AGENT_MCP_RATE_PER_MIN)
 * independent of ai_policy's global 60/min LRU, keyed by user_id with its own limit.
 * Reuses the shared component ai_rate_limit_t (services/ai/policy/rate_limit.h);
 * see that header for the responsibility boundary, do not merge into one instance. */
ai_rate_limit_t* s_mcp_rate_limit = NULL;
pthread_mutex_t  s_mcp_rate_lock = PTHREAD_MUTEX_INITIALIZER;

#include "mcp_bridge_internal.h"

const csilk_ai_tool_t*
mcp_bridge_merge_tools(csilk_db_pool_t* pool, int64_t user_id, size_t* out_count)
{
    if (!out_count) {
        return NULL;
    }
    *out_count = 0;

    /* 1) Static array of built-in tools (not counted in merged heap, but copied into merged array for unified freeing) */
    size_t                 builtin_count = 0;
    const csilk_ai_tool_t* builtin = ai_tool_get_csilk_definitions(&builtin_count);
    size_t                 off = 0; /* Number of filled entries; OOM rollback boundary */

    /* 2) Load tool cache of the current user's enabled MCP servers (JOIN mcp_server enabled=1),
       and filter out expired tools by cache TTL (design section 9 PICO_AGENT_MCP_CACHE_TTL). */
    mf_mcp_server_tool_t* cached = NULL;
    size_t                cached_count = 0;
    if (pool && user_id > 0) {
        int rc = mf_mcp_server_tool_repo_load_for_user(pool, user_id, &cached, &cached_count);
        if (rc != 0) {
            cached = NULL;
            cached_count = 0;
        }
    }

    /* 2b) TTL filtering: build a compact subset of non-expired entries into kept, free original cached */
    int ttl = mf_mcp_config_cache_ttl_sec();
    if (cached && cached_count > 0 && ttl > 0) {
        mf_mcp_server_tool_t* kept =
            (mf_mcp_server_tool_t*)calloc(cached_count, sizeof(mf_mcp_server_tool_t));
        size_t kept_count = 0;
        if (kept) {
            for (size_t i = 0; i < cached_count; i++) {
                if (!mcp_tool_is_stale(&cached[i], ttl)) {
                    kept[kept_count++] = cached[i];
                }
            }
            free(cached); /* Free the original list; kept takes over the non-expired entries */
            cached = kept;
            cached_count = kept_count;
        }
    }

    size_t total = builtin_count + cached_count;
    if (total == 0) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        *out_count = 0;
        return NULL;
    }

    csilk_ai_tool_t* merged = (csilk_ai_tool_t*)calloc(total, sizeof(csilk_ai_tool_t));
    if (!merged) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        *out_count = 0;
        return NULL;
    }

    /* 3a) Deep-copy built-in entries (name/description heap strings, parameters_json deep-copied schema),
     *     so all pointers inside merged entries are uniformly heap-allocated and free_merged can free them safely */
    for (size_t i = 0; i < builtin_count; i++) {
        char* bname =
            (char*)calloc(1, strlen(builtin[i].function.name ? builtin[i].function.name : "") + 1);
        char* bdesc = (char*)calloc(
            1, strlen(builtin[i].function.description ? builtin[i].function.description : "") + 1);
        if (!bname || !bdesc) {
            free(bname);
            free(bdesc);
            goto oom;
        }
        if (bname) {
            strcpy(bname, builtin[i].function.name ? builtin[i].function.name : "");
        }
        if (bdesc) {
            strcpy(bdesc, builtin[i].function.description ? builtin[i].function.description : "");
        }
        /* csilk_json_copy returns NULL for immutable JSON (u.ival non-NULL, u.raw NULL)
            due to the !v->u.raw check, causing the LLM to receive no schema.
            Use serialize->parse deep copy instead to guarantee parameters_json is always available. */
        csilk_json_t* bparams = NULL;
        if (builtin[i].function.parameters_json) {
            size_t blen = 0;
            char*  bstr =
                csilk_json_serialize((csilk_json_t*)builtin[i].function.parameters_json, &blen);
            if (bstr) {
                bparams = csilk_json_parse(bstr);
                free(bstr);
            }
            if (!bparams) {
                bparams = csilk_json_object(); /* Fall back to an empty schema on serialization/parse failure */
            }
        }
        merged[off] = (csilk_ai_tool_t){
            .type = "function",
            .function =
                {
                           .name = bname,
                           .description = bdesc,
                           .parameters_json = bparams,
                           },
        };
        off++;
    }

    /* 3b) Append MCP remote tools (name/description/parameters_json all heap-allocated) */
    for (size_t i = 0; i < cached_count; i++) {
        const mf_mcp_server_tool_t* t = &cached[i];

        /* Format name uniformly as LLM-API-safe "mcp__<id>__<sanitized_tool>" (<=64 chars),
            avoiding colons/illegal chars in legacy DB cache triggering HTTP 400. */
        char llm_name[MF_MCP_LLM_TOOL_NAME_MAX + 1];
        mf_mcp_format_qualified_name(
            t->server_id,
            t->tool_name[0] ? t->tool_name : t->qualified_name,
            llm_name,
            sizeof(llm_name));
        char* qn = (char*)calloc(1, strlen(llm_name) + 1);
        if (!qn) {
            goto oom;
        }
        strcpy(qn, llm_name);

        char* desc = (char*)calloc(1, MF_MCP_TOOL_DESC_MAX);
        if (!desc) {
            free(qn);
            goto oom;
        }
        snprintf(desc,
                 MF_MCP_TOOL_DESC_MAX,
                 "%.511s",
                 t->description[0] ? t->description : "(MCP remote tool)");

        /* parameters_json: input_schema is a string scalar of the DB row's JSON (dual-engine contract),
            the directly parsed yyjson_doc has no lifetime relationship with the row doc and can be held
            long-term and freed by mcp_bridge_free_merged. Avoids a double allocation of free-then-create-empty-object. */
        csilk_json_t* params = NULL;
        if (t->input_schema[0]) {
            params = csilk_json_parse(t->input_schema);
            if (!params || mcp_schema_has_external_ref(t->input_schema)) {
                if (params) {
                    csilk_json_free(params);
                }
                params = csilk_json_object(); /* Fall back to an empty schema on parse failure or external $ref */
            }
        } else {
            params = csilk_json_object();
        }

        merged[off] = (csilk_ai_tool_t){
            .type = "function",
            .function =
                {
                           .name = qn,
                           .description = desc,
                           .parameters_json = params,
                           },
        };
        off++;
    }

    if (cached) {
        mf_mcp_server_tool_repo_free_list(cached, cached_count);
    }
    *out_count = total;
    return merged;

oom:
    /* Partial-success rollback: free heap pointers of filled entries (0..off-1) + the array itself */
    for (size_t k = 0; k < off; k++) {
        free((void*)merged[k].function.name);
        free((void*)merged[k].function.description);
        if (merged[k].function.parameters_json) {
            csilk_json_free((csilk_json_t*)merged[k].function.parameters_json);
        }
    }
    free(merged);
    if (cached) {
        mf_mcp_server_tool_repo_free_list(cached, cached_count);
    }
    *out_count = 0;
    return NULL;
}

void
mcp_bridge_free_merged(const csilk_ai_tool_t* arr, size_t count)
{
    if (!arr || count == 0) {
        return;
    }
    /* Each name/description in the array is a heap string and parameters_json a heap schema; deep-free all uniformly */
    for (size_t i = 0; i < count; i++) {
        free((void*)arr[i].function.name);
        free((void*)arr[i].function.description);
        if (arr[i].function.parameters_json) {
            csilk_json_free((csilk_json_t*)arr[i].function.parameters_json);
        }
    }
    free((void*)arr);
}

/* ================================================================== */
/* dispatcher routing target: execute a single "mcp__<id>__<tool>" (compatible with legacy "mcp:<id>:<tool>") call */
/* ================================================================== */

char*
mcp_bridge_dispatch(const ai_tool_context_t* ctx, const char* tool_name, const csilk_json_t* args)
{
    /* 1. Authentication */
    if (!ctx || ctx->user_id <= 0) {
        return strdup("{\"error\":\"unauthorized: unauthenticated user context\"}");
    }
    if (!tool_name || !tool_name[0]) {
        return strdup("{\"error\":\"missing tool name\"}");
    }

    /* 2. Parse the qualified name */
    int64_t server_id = 0;
    char    bare_tool[128] = {0};
    if (parse_mcp_qualified_name(tool_name, &server_id, bare_tool, sizeof(bare_tool)) != 0) {
        return strdup("{\"error\":\"malformed MCP tool name (expected mcp__<serverId>__<tool>)\"}");
    }

    /* 3. Get server config (validate ownership + enabled) */
    mf_mcp_server_t server;
    memset(&server, 0, sizeof(server));
    int find_rc = mf_mcp_server_repo_find_by_id(ctx->pool, ctx->user_id, server_id, &server);
    if (find_rc == 1) {
        return mcp_err_response("mcp_server_unknown", "no such MCP server");
    }
    if (find_rc < 0) {
        return mcp_err_response("mcp_server_lookup_failed", NULL);
    }
    if (!server.enabled) {
        return mcp_err_response("mcp_server_disabled", NULL);
    }
    if (server.transport == MCP_TRANSPORT_STDIO && ctx->pool &&
        !mf_auth_repo_is_instance_admin(ctx->pool, ctx->user_id)) {
        return mcp_err_response("mcp_permission_denied", "stdio MCP server requires admin privilege");
    }

    /* 4. R-MCP policy evaluation: permission required by cached risk_level + mutation */
    mf_mcp_server_tool_t* cached = NULL;
    size_t                cached_count = 0;
    mf_mcp_server_tool_t* target = NULL;
    if (ctx->pool) {
        int rc = mf_mcp_server_tool_repo_load(
            ctx->pool, ctx->user_id, server_id, &cached, &cached_count);
        if (rc == 0 && cached) {
            for (size_t i = 0; i < cached_count; i++) {
                char cand[MF_MCP_LLM_TOOL_NAME_MAX + 1];
                mf_mcp_format_qualified_name(server_id, cached[i].tool_name, cand, sizeof(cand));
                if (strcmp(cached[i].tool_name, bare_tool) == 0 ||
                    strcmp(cand, tool_name) == 0 ||
                    strcmp(cached[i].qualified_name, tool_name) == 0) {
                    target = &cached[i];
                    snprintf(bare_tool, sizeof(bare_tool), "%s", cached[i].tool_name);
                    break;
                }
            }
        }
    }
    mf_mcp_server_tool_t anon = {0};
    if (!target) {
        /* Cache miss / unknown tool: conservatively treat as high risk + mutation and trigger the policy confirmation threshold */
        anon.is_mutation = true;
        snprintf(anon.risk_level, sizeof(anon.risk_level), "%s", "high");
        target = &anon;
    }

    ai_permission_level_t perm = mcp_perm_for_tool(target);
    ai_risk_level_t       risk = mcp_risk_string_to_level(target->risk_level);
    if (target->is_mutation) {
        risk = risk < AI_RISK_MEDIUM ? AI_RISK_MEDIUM : risk;
    }

    /* Permission check (mutation requires WRITE) */
    if (perm > AI_PERM_READ && !(ctx->permissions & (1u << perm))) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        return strdup("{\"error\":\"mcp_permission_denied: write permission required\"}");
    }

    /* MCP-specific rate limit (design section 5 rate_limited / section 9 PICO_AGENT_MCP_RATE_PER_MIN).
       Independent of ai_policy's global 60/min LRU; returns structured mcp_rate_limited on excess. */
    if (!mcp_rate_limit_check(ctx->user_id, mf_mcp_config_rate_per_min())) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        return mcp_err_response("mcp_rate_limited", "MCP per-user rate limit exceeded");
    }

    /* Unified policy engine evaluation (rate limit + confirmation); second gate read-only, frequency already counted by outer loop */
    ai_policy_decision_t* decision =
        ai_policy_evaluate_ex(ctx->user_id, ctx->session_id, tool_name, args, risk, false);
    if (!decision || !decision->allowed) {
        char reason_buf[256];
        if (decision && decision->reason[0]) {
            snprintf(reason_buf, sizeof(reason_buf), "%s", decision->reason);
        } else if (decision) {
            snprintf(reason_buf, sizeof(reason_buf), "%s", "blocked by policy");
        } else {
            snprintf(reason_buf, sizeof(reason_buf), "%s", "Policy rejection");
        }
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        if (decision) {
            ai_policy_decision_free(decision);
        }
        csilk_json_t* err = csilk_json_object();
        csilk_json_add_string(err, "error", "policy_denied");
        csilk_json_add_string(err, "reason", reason_buf);
        size_t len = 0;
        char*  out = csilk_json_serialize(err, &len);
        csilk_json_free(err);
        return out ? out : strdup("{\"error\":\"policy check failed\"}");
    }
    if (decision->requires_confirmation) {
        if (cached) {
            mf_mcp_server_tool_repo_free_list(cached, cached_count);
        }
        ai_policy_decision_free(decision);
        return mcp_err_response("confirmation_required",
                                "MCP tool call requires explicit user confirmation");
    }
    ai_policy_decision_free(decision);
    if (cached) {
        mf_mcp_server_tool_repo_free_list(cached, cached_count);
        cached = NULL;
    }

    /* 5. Cooperative cancellation: do not make a remote call when the user cancels the conversation */
    if (ctx->cancel_token && *ctx->cancel_token) {
        return mcp_err_response("mcp_cancelled", "MCP tool call cancelled");
    }

    /* 6. Acquire client and handshake (stdio reuses an initialized session in the pool; if pool disabled/full falls back to short-lived) */
    char             err[256] = {0};
    mf_mcp_client_t* c;
    int              pooled = 0;
    if (server.transport == MCP_TRANSPORT_STDIO) {
        c = mf_mcp_stdio_pool_acquire(ctx->user_id, server_id, &server, err, sizeof(err));
        if (!c) {
            const char* code = mcp_classify_error(err, server.transport);
            return mcp_err_response(code, err[0] ? err : "mcp stdio pool acquire failed");
        }
        pooled = 1; /* Pool entry: release later rather than free */
    } else {
        c = mf_mcp_client_new(&server);
        if (!c) {
            return mcp_err_response("mcp_client_alloc_failed", "mcp_client_alloc_failed");
        }
        if (mf_mcp_client_initialize(c, err, sizeof(err)) != 0) {
            const char* code = mcp_classify_error(err, server.transport);
            mf_mcp_client_free(c);
            return mcp_err_response(code, err[0] ? err : "mcp initialize failed");
        }
    }

    /* Serialize tool arguments (use a local empty object when args is NULL; serialize does not take ownership so free manually) */
    char* args_str = NULL;
    if (args) {
        size_t args_len = 0;
        args_str = csilk_json_serialize(args, &args_len);
    }
    if (!args_str) {
        csilk_json_t* empty = csilk_json_object();
        if (empty) {
            size_t empty_len = 0;
            args_str = csilk_json_serialize(empty, &empty_len);
            csilk_json_free(empty);
        }
        if (!args_str) {
            args_str = strdup("{}");
        }
    }

    mf_mcp_client_set_cancel_token(c, ctx->cancel_token);
    char* result = mf_mcp_client_call_tool(c, bare_tool, args_str, err, sizeof(err));
    mf_mcp_client_set_cancel_token(c, NULL);
    free(args_str);
    int call_failed = (result == NULL) || (err[0] != '\0');
    /* stdio pool entry: return to pool on success, destroy child process directly on failure/timeout to prevent response mismatch; HTTP short-lived freed directly */
    if (pooled) {
        if (call_failed) {
            mf_mcp_stdio_pool_discard(c);
        } else {
            mf_mcp_stdio_pool_release(c);
        }
    } else {
        mf_mcp_client_free(c);
    }

    /* 7. Audit archive */
    bool              is_err = (result != NULL) && ai_tool_result_is_error(result);
    ai_audit_record_t audit = {
        .stage = AI_AUDIT_STAGE_EXECUTION,
        .actor_id = ctx->user_id,
        .session_id = ctx->session_id,
        .risk = risk,
        .timestamp = (int64_t)time(NULL),
        .success = !is_err && !call_failed,
    };
    snprintf(audit.tool, sizeof(audit.tool), "%s", tool_name);
    snprintf(audit.result_summary,
             sizeof(audit.result_summary),
             (is_err || call_failed) ? "MCP tool call failed" : "MCP tool call succeeded");
    ai_audit_log(&audit);

    /* Call failure or empty result: produce a structured error code for the LLM to distinguish failure types (design section 5) */
    if (call_failed) {
        if (result) {
            free(result);
        }
        const char* code = mcp_classify_error(err, server.transport);
        const char* msg = err[0] ? err : "empty MCP tool result";
        return mcp_err_response(code, msg);
    }
    return result ? result : mcp_err_response("mcp_remote_error", "empty MCP tool result");
}

/* ================================================================== */
/* controller /test + /refresh implementation                                   */
/* ================================================================== */

int
mcp_bridge_refresh_server(
    csilk_db_pool_t* pool, int64_t user_id, int64_t server_id, size_t* out_count, char** out_err)
{
    if (out_count) {
        *out_count = 0;
    }
    if (out_err) {
        *out_err = NULL;
    }
    if (!pool || user_id <= 0 || server_id <= 0) {
        if (out_err) {
            *out_err = strdup("invalid arguments");
        }
        return -1;
    }

    /* Get server config (validate ownership) */
    mf_mcp_server_t server;
    memset(&server, 0, sizeof(server));
    int find_rc = mf_mcp_server_repo_find_by_id(pool, user_id, server_id, &server);
    if (find_rc == 1) {
        if (out_err) {
            *out_err = strdup("no such MCP server");
        }
        return -1;
    }
    if (find_rc < 0) {
        if (out_err) {
            *out_err = strdup("mcp_server_lookup_failed");
        }
        return -1;
    }
    if (server.transport == MCP_TRANSPORT_STDIO &&
        !mf_auth_repo_is_instance_admin(pool, user_id)) {
        if (out_err) {
            *out_err = strdup("stdio MCP server requires admin privilege");
        }
        return -1;
    }

    /* Establish client -> initialize -> tools/list */
    mf_mcp_client_t* c = mf_mcp_client_new(&server);
    if (!c) {
        if (out_err) {
            *out_err = strdup("mcp_client_alloc_failed");
        }
        return -1;
    }

    char err[256] = {0};
    if (mf_mcp_client_initialize(c, err, sizeof(err)) != 0) {
        const char* msg = err[0] ? err : "mcp initialize failed";
        mf_mcp_client_free(c);
        if (out_err) {
            *out_err = strdup(msg);
        }
        return -1;
    }

    mf_mcp_server_tool_t* tools = NULL;
    size_t                count = 0;
    int                   list_rc = mf_mcp_client_list_tools(c, server_id, user_id, &tools, &count);
    mf_mcp_client_free(c);

    if (list_rc != 0) {
        if (tools) {
            free(tools);
        }
        if (out_err) {
            *out_err = strdup("tools/list failed");
        }
        return -1;
    }

    /* Write back cache + discovered_at */
    int upsert_rc = mf_mcp_server_tool_repo_upsert(pool, user_id, server_id, tools, count);
    if (tools) {
        free(tools);
    }
    if (upsert_rc != 0) {
        if (out_err) {
            *out_err = strdup("failed to upsert tool cache");
        }
        return -1;
    }

    /* Update server discovered_at (non-fatal failure, tool cache already succeeded) */
    if (mf_mcp_server_repo_touch_discovered(pool, user_id, server_id) != 0) {
        /* Non-fatal */
    }

    if (out_count) {
        *out_count = count;
    }
    return 0;
}
