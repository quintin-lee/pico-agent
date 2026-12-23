#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>

#include "services/ai/policy/rate_limit.h"

/* MCP-specific rate limiter instance state and lock; constructed lazily by mcp_rate_limit_check (protected by s_mcp_rate_lock).
   Two independent instances from ai_policy's global 60/min limiter; see rate_limit.h for responsibility boundary. */
extern ai_rate_limit_t* s_mcp_rate_limit;
extern pthread_mutex_t  s_mcp_rate_lock;

/* Returns true if rate limit allows; false if rate limited (caller should reject).
   limit_per_min <= 0 means MCP-specific rate limiting disabled, passes through.
   Reuses the shared component ai_rate_limit_t (eliminating duplicate implementation with policy.c). */
static bool
mcp_rate_limit_check(int64_t user_id, int limit_per_min)
{
    if (user_id <= 0 || limit_per_min <= 0) {
        return true;
    }

    pthread_mutex_lock(&s_mcp_rate_lock);
    if (!s_mcp_rate_limit) {
        s_mcp_rate_limit = ai_rate_limit_new(); /* Lazy construction on first use */
    }
    bool ok = s_mcp_rate_limit
                  ? ai_rate_limit_check(s_mcp_rate_limit, user_id, limit_per_min, true)
                  : true; /* OOM: conservatively allow, do not amplify denials */
    pthread_mutex_unlock(&s_mcp_rate_lock);
    return ok;
}

/* ================================================================== */
/* Tool cache TTL (design section 9 PICO_AGENT_MCP_CACHE_TTL)
 * Conservatively keep when fetched_at is empty or unparseable (do not skip).
 * ================================================================== */
static bool
mcp_tool_is_stale(const mf_mcp_server_tool_t* tool, int cache_ttl_sec)
{
    if (cache_ttl_sec <= 0) {
        return false; /* TTL not enabled, never expires */
    }
    if (!tool->fetched_at[0]) {
        return false; /* No timestamp, conservatively keep */
    }
    struct tm tm_buf;
    memset(&tm_buf, 0, sizeof(tm_buf));
    const char* parsed_end = strptime(tool->fetched_at, "%Y-%m-%d %H:%M:%S", &tm_buf);
    if (!parsed_end || tm_buf.tm_year == 0) {
        return false;                                         /* Parse failed / empty, conservatively keep */
    }
    time_t fetched = timegm(&tm_buf);
    if (fetched == (time_t)-1) {
        return false;
    }
    return (time(NULL) - fetched) > (time_t)cache_ttl_sec;
}

/* ================================================================== */
/* Parse "mcp__<serverId>__<toolName>" (compatible with legacy "mcp:<serverId>:<toolName>") */
/* ================================================================== */

/*
 * Returns 0 on success; 1 if format does not match.
 * tool_buf at least 128 bytes; server_id is the parsed 64-bit integer.
 */
static int
parse_mcp_qualified_name(const char* qualified,
                         int64_t*    out_server_id,
                         char*       out_tool,
                         size_t      out_tool_sz)
{
    if (!qualified || !out_server_id || !out_tool || out_tool_sz == 0) {
        return 1;
    }
    if (strncmp(qualified, "mcp__", 5) == 0) {
        const char* after_prefix = qualified + 5;
        char        id_buf[32] = {0};
        size_t      i = 0;
        while (after_prefix[i] >= '0' && after_prefix[i] <= '9' && i < sizeof(id_buf) - 1) {
            id_buf[i] = after_prefix[i];
            i++;
        }
        if (i == 0 || after_prefix[i] != '_' || after_prefix[i + 1] != '_') {
            return 1;
        }
        *out_server_id = strtoll(id_buf, NULL, 10);
        const char* tool_start = after_prefix + i + 2;
        if (!tool_start[0]) {
            return 1;
        }
        strncpy(out_tool, tool_start, out_tool_sz - 1);
        out_tool[out_tool_sz - 1] = '\0';
        return 0;
    }
    if (strncmp(qualified, "mcp:", 4) == 0) {
        const char* after_prefix = qualified + 4;
        char        id_buf[32] = {0};
        size_t      i = 0;
        while (after_prefix[i] && after_prefix[i] != ':' && i < sizeof(id_buf) - 1) {
            id_buf[i] = after_prefix[i];
            i++;
        }
        if (i == 0 || after_prefix[i] != ':') {
            return 1; /* Missing second colon */
        }
        *out_server_id = strtoll(id_buf, NULL, 10);

        const char* tool_start = after_prefix + i + 1;
        if (!tool_start[0]) {
            return 1; /* Empty tool name */
        }
        strncpy(out_tool, tool_start, out_tool_sz - 1);
        out_tool[out_tool_sz - 1] = '\0';
        return 0;
    }
    return 1;
}

/* Map risk_level string to ai_risk_level_t; unknown/empty -> AI_RISK_LOW */
static ai_risk_level_t
mcp_risk_string_to_level(const char* s)
{
    if (!s || !s[0]) {
        return AI_RISK_LOW;
    }
    if (strcasecmp(s, "high") == 0) {
        return AI_RISK_HIGH;
    }
    if (strcasecmp(s, "critical") == 0) {
        return AI_RISK_CRITICAL;
    }
    if (strcasecmp(s, "medium") == 0) {
        return AI_RISK_MEDIUM;
    }
    return AI_RISK_LOW;
}

/* Map permission requirement to ai_permission_level_t; mutation tools require WRITE. */
static ai_permission_level_t
mcp_perm_for_tool(const mf_mcp_server_tool_t* tool)
{
    return tool->is_mutation ? AI_PERM_WRITE : AI_PERM_READ;
}

/* Map generic client-layer error strings to structured LLM-visible error codes defined in design section 5.
   Of the 8 categories, transport_down/timeout/auth_failed/remote_error are inferred from client error string
   signatures + transport type; unknown signatures fall back to remote_error.
   Necessary note: client only returns opaque err strings; classification here lets the LLM distinguish
   'remote timeout' from 'authentication failure'. */
static const char*
mcp_classify_error(const char* err, int transport)
{
    if (!err || !err[0]) {
        return "mcp_remote_error";
    }
    /* HTTP 4xx authentication/authorization class */
    if (strstr(err, "401") || strstr(err, "403") || strstr(err, "unauthorized") ||
        strstr(err, "forbidden") || strstr(err, "auth failed")) {
        return "mcp_auth_failed";
    }
    /* Timeout signatures (curl 28 / stdio budget exhausted) */
    if (strstr(err, "timeout") || strstr(err, "timed out") || strstr(err, "curl 28")) {
        return "mcp_timeout";
    }
    /* Transport disconnect / child did not respond (transport_down) */
    if (strstr(err, "transport") || strstr(err, "curl init") ||
        strstr(err, "produced no response") || strstr(err, "write failed") ||
        strstr(err, "read failed") || strstr(err, "fork failed") || strstr(err, "pipe()") ||
        strstr(err, "broken pipe") || strstr(err, "POLLNVAL") || strstr(err, "connect")) {
        return "mcp_transport_down";
    }
    /* Remote returned a response but not valid JSON / not 2xx */
    if (strstr(err, "not valid JSON") || strstr(err, "invalid JSON") || strstr(err, "no result") ||
        strstr(err, "http=")) {
        return "mcp_remote_error";
    }
    /* Parameter schema validation failure (client-side schema issue) */
    if (strstr(err, "schema")) {
        return "mcp_schema_invalid";
    }
    (void)transport;
    return "mcp_remote_error";
}

/* Assemble {error:code, detail:msg} and return a heap string (caller frees). */
static char*
mcp_err_response(const char* code, const char* detail)
{
    csilk_json_t* eo = csilk_json_object();
    if (!eo) {
        return NULL;
    }
    csilk_json_add_string(eo, "error", code ? code : "mcp_remote_error");
    if (detail && detail[0]) {
        csilk_json_add_string(eo, "detail", detail);
    }
    size_t len = 0;
    char*  out = csilk_json_serialize(eo, &len);
    csilk_json_free(eo);
    if (out) {
        return out;
    }
    /* Serialize OOM: fall back to a static safe string (heap-allocated for caller to free) */
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", code ? code : "mcp_remote_error");
    return strdup(buf);
}

/* ================================================================== */
/* Tool definition merging                                                       */
/* ================================================================== */

/* Detect whether a schema contains external $ref (http/https/urn etc. that the LLM cannot resolve).
   Read the raw schema string directly rather than a csilk_json_t view: the view borrows the TLS scratch ring
   buffer (which wraps and overwrites old slots on deep nesting), and $ref can only appear as a top-level/nested
   key name in an object, so text-scanning for the "$ref" key determines this accurately.
   The csilk JSON API has no remove, so the policy is: when an external $ref is found, degrade the whole schema
   to an empty object (external references are meaningless to the LLM and may be malicious); keep internal # refs.
   design section 15(4) $ref whitelist. */
static bool
mcp_schema_has_external_ref(const char* schema_json)
{
    if (!schema_json || !schema_json[0]) {
        return false;
    }
    const char* p = schema_json;
    while ((p = strstr(p, "\"$ref\"")) != NULL) {
        /* Locate the immediately following string value */
        const char* v = p + 6; /* Skip "\"$ref\"" */
        while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r') {
            v++;
        }
        if (*v == ':') {
            v++;
            while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r') {
                v++;
            }
            if (*v == '"') {
                v++;
                if (*v && *v != '#') {
                    return true; /* External reference (http/https/urn etc.) */
                }
            }
        }
        p += 6;
    }
    return false;
}
