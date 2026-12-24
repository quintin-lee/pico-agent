/**
 * @file rate_limit.c
 * @brief Rate limiting middleware implementation for sensitive auth endpoints and /mcp
 *
 * Uses a monotonic-clock (CLOCK_MONOTONIC) per-entity (IP+path / user or unauthenticated IP)
 * bucketed sliding window algorithm:
 *  - High-frequency flooding from a single attack source uses only 1 bucket, preventing a fixed event ring buffer
 *    from being flushed/overwritten by large event volumes;
 *  - Eviction first clears expired stale buckets; when the table is full, prefers evicting the lowest-frequency /
 *    least-recently-active low-risk bucket, protecting active high-risk rate-limit state from eviction.
 */

#include "interfaces/http/middlewares/rate_limit.h"
#include "common/response.h"
#include "common/ctx.h"
#include "common/jwt.h"
#include "infrastructure/config/secret.h"
#include "csilk/core/ctx/context.h"
#include "csilk/core/ctx/response.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static bool
rate_limit_trust_proxy(void)
{
    char        buf[16] = {0};
    const char* v = config_env_get("TRUST_PROXY", buf, sizeof(buf), NULL);
    if (!v || !v[0]) {
        v = getenv("PICO_AGENT_TRUST_PROXY");
    }
    return v && (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0);
}

static void
sanitize_ip_token(const char* raw, char* out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!raw || !raw[0]) {
        return;
    }
    size_t n = 0;
    for (const char* p = raw; *p && n + 1 < out_cap; p++) {
        unsigned char ch = (unsigned char)*p;
        if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
            (ch >= 'A' && ch <= 'F') || ch == '.' || ch == ':') {
            out[n++] = (char)ch;
        }
    }
    out[n] = '\0';
}

static bool
extract_rightmost_xff_ip(const char* xff, char* out, size_t out_cap)
{
    if (!xff || !xff[0] || !out || out_cap == 0) {
        return false;
    }
    const char* end = xff + strlen(xff);
    while (end > xff && (*(end - 1) == ' ' || *(end - 1) == '\t' || *(end - 1) == ',')) {
        end--;
    }
    if (end == xff) {
        return false;
    }
    const char* start = end;
    while (start > xff && *(start - 1) != ',') {
        start--;
    }
    while (start < end && (*start == ' ' || *start == '\t')) {
        start++;
    }
    size_t raw_len = (size_t)(end - start);
    if (raw_len == 0 || raw_len >= 128) {
        return false;
    }
    char token[128];
    memcpy(token, start, raw_len);
    token[raw_len] = '\0';
    sanitize_ip_token(token, out, out_cap);
    return out[0] != '\0';
}

static void
rate_limit_effective_ip(csilk_ctx_t* c, char* out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    if (!c) {
        snprintf(out, out_cap, "unknown");
        return;
    }
    /* When TRUST_PROXY is off, temporarily mask X-Forwarded-For / X-Real-IP headers,
     * so csilk v1.2.0's csilk_ctx_get_client_ip(c) falls back to the real peer IP of the underlying TCP socket;
     * when TRUST_PROXY is on, prefer X-Real-IP or the rightmost hop of X-Forwarded-For set by a trusted reverse proxy,
     * preventing clients from forging the leftmost X-Forwarded-For to bypass rate limits. */
    bool trust_proxy = rate_limit_trust_proxy();
    if (trust_proxy) {
        const char* xreal = csilk_ctx_get_header(c, "X-Real-IP");
        if (xreal && xreal[0] != '\0') {
            sanitize_ip_token(xreal, out, out_cap);
            if (out[0] != '\0') {
                return;
            }
        }
        const char* xff = csilk_ctx_get_header(c, "X-Forwarded-For");
        if (extract_rightmost_xff_ip(xff, out, out_cap)) {
            return;
        }
    }

    bool has_xff = false;
    bool has_xreal = false;
    char xff_save[512] = {0};
    char xreal_save[256] = {0};

    if (!trust_proxy) {
        const char* orig_xff = csilk_ctx_get_header(c, "X-Forwarded-For");
        if (orig_xff && orig_xff[0] != '\0') {
            snprintf(xff_save, sizeof(xff_save), "%s", orig_xff);
            has_xff = true;
            csilk_ctx_set_request_header(c, "X-Forwarded-For", "");
        }
        const char* orig_xreal = csilk_ctx_get_header(c, "X-Real-IP");
        if (orig_xreal && orig_xreal[0] != '\0') {
            snprintf(xreal_save, sizeof(xreal_save), "%s", orig_xreal);
            has_xreal = true;
            csilk_ctx_set_request_header(c, "X-Real-IP", "");
        }
    }

    const char* ip = csilk_ctx_get_client_ip(c);
    sanitize_ip_token(ip, out, out_cap);
    if (out[0] == '\0') {
        snprintf(out, out_cap, "unknown");
    }

    if (has_xff) {
        csilk_ctx_set_request_header(c, "X-Forwarded-For", xff_save);
    }
    if (has_xreal) {
        csilk_ctx_set_request_header(c, "X-Real-IP", xreal_save);
    }
}

#define RATE_LIMIT_WINDOW_SEC 60
#define RATE_LIMIT_MAX_REQS 10
#define AUTH_BUCKET_CAP 2048

typedef struct {
    bool    active;
    char    path[64];
    char    ip[64];
    int64_t ts[RATE_LIMIT_MAX_REQS]; /**< precise sliding-window timestamp slot */
    int     head;
    int     count;
    int64_t last_seen;
} auth_bucket_t;

static auth_bucket_t   auth_buckets[AUTH_BUCKET_CAP];
static pthread_mutex_t g_rate_limit_mutex = PTHREAD_MUTEX_INITIALIZER;

static int64_t
monotonic_now_sec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return (int64_t)time(NULL);
    }
    return (int64_t)ts.tv_sec;
}

static bool
is_im_bind_auth_path(const char* path)
{
    if (!path) {
        return false;
    }
    size_t plen = strlen(path);
    if (plen <= 18 || strncmp(path, "/api/im/", 8) != 0 ||
        strncmp(path + plen - 10, "/bind-auth", 10) != 0) {
        return false;
    }
    size_t seg_len = plen - 18;
    if (seg_len == 0 || seg_len > 32) {
        return false;
    }
    for (size_t i = 0; i < seg_len; i++) {
        unsigned char ch = (unsigned char)path[8 + i];
        bool          ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static void
auth_bucket_prune(auth_bucket_t* b, int64_t now)
{
    while (b->count > 0 && (now - b->ts[b->head]) > RATE_LIMIT_WINDOW_SEC) {
        b->head = (b->head + 1) % RATE_LIMIT_MAX_REQS;
        b->count--;
    }
}

static auth_bucket_t*
auth_find_or_alloc_bucket(const char* limit_path, const char* safe_ip, int64_t now)
{
    int empty_idx = -1;
    int victim_idx = 0;

    for (int i = 0; i < AUTH_BUCKET_CAP; i++) {
        auth_bucket_t* b = &auth_buckets[i];
        if (!b->active) {
            if (empty_idx < 0) {
                empty_idx = i;
            }
            continue;
        }

        auth_bucket_prune(b, now);
        if (b->count == 0 && (now - b->last_seen) > RATE_LIMIT_WINDOW_SEC) {
            b->active = false;
            if (empty_idx < 0) {
                empty_idx = i;
            }
            continue;
        }

        if (strncmp(b->path, limit_path, sizeof(b->path) - 1) == 0 &&
            strncmp(b->ip, safe_ip, sizeof(b->ip) - 1) == 0) {
            return b;
        }

        /* If the table is full, prefer evicting buckets below the rate-limit threshold with the lowest count and least recent activity, preserving active ban state */
        auth_bucket_t* v = &auth_buckets[victim_idx];
        if (!v->active) {
            victim_idx = i;
        } else {
            bool b_blocked = (b->count >= RATE_LIMIT_MAX_REQS);
            bool v_blocked = (v->count >= RATE_LIMIT_MAX_REQS);
            if ((!b_blocked && v_blocked) ||
                (b_blocked == v_blocked &&
                 (b->count < v->count || (b->count == v->count && b->last_seen < v->last_seen)))) {
                victim_idx = i;
            }
        }
    }

    int            slot = (empty_idx >= 0) ? empty_idx : victim_idx;
    auth_bucket_t* target = &auth_buckets[slot];
    memset(target, 0, sizeof(*target));
    target->active = true;
    snprintf(target->path, sizeof(target->path), "%s", limit_path);
    snprintf(target->ip, sizeof(target->ip), "%s", safe_ip);
    target->last_seen = now;
    return target;
}

void
rate_limit_auth_middleware(csilk_ctx_t* c)
{
    const char* path = csilk_ctx_get_path(c);
    if (!path) {
        csilk_next(c);
        return;
    }

    bool        is_im_bind = is_im_bind_auth_path(path);
    const char* limit_path = is_im_bind ? "/api/im/bind-auth" : path;

    if (!is_im_bind && strcmp(path, "/api/auth/login") != 0 &&
        strcmp(path, "/api/auth/register") != 0 && strcmp(path, "/api/system/setup") != 0 &&
        strcmp(path, "/api/auth/2fa/verify-login") != 0 &&
        strcmp(path, "/api/auth/oauth/callback") != 0 &&
        strcmp(path, "/api/auth/mobile/refresh") != 0) {
        csilk_next(c);
        return;
    }

    char safe_ip[64];
    rate_limit_effective_ip(c, safe_ip, sizeof(safe_ip));
    int64_t now = monotonic_now_sec();

    pthread_mutex_lock(&g_rate_limit_mutex);
    auth_bucket_t* b = auth_find_or_alloc_bucket(limit_path, safe_ip, now);
    b->last_seen = now;

    if (b->count >= RATE_LIMIT_MAX_REQS) {
        pthread_mutex_unlock(&g_rate_limit_mutex);
        csilk_json_t* resp = csilk_json_object();
        csilk_json_add_number(resp, "code", 1004);
        csilk_json_add_string(resp, "message", "Too many requests, please retry later");
        csilk_ctx_set_header(c, "Retry-After", "60");
        csilk_json(c, CSILK_STATUS_TOO_MANY_REQUESTS, resp);
        csilk_abort(c);
        return;
    }

    int tail = (b->head + b->count) % RATE_LIMIT_MAX_REQS;
    b->ts[tail] = now;
    b->count++;
    pthread_mutex_unlock(&g_rate_limit_mutex);

    csilk_next(c);
}

/* ================================================================== */
/* /mcp per-user & unauthenticated IP rate limiting (per-entity bucketed sliding sub-window, flood-eviction resistant)  */
/* ================================================================== */

#define MCP_RATE_MAX_PER_MIN 120
#define MCP_UNAUTH_RATE_MAX_PER_MIN 30
#define MCP_BUCKET_CAP 1024
#define MCP_SUB_SLOTS 6
#define MCP_SLOT_SEC 10 /* 6 * 10s = 60s sliding time window */

typedef struct {
    bool     active;
    int64_t  user_id; /**< >0 for authenticated user, 0 for unauthenticated IP request */
    char     ip[64];
    int64_t  slot_epoch[MCP_SUB_SLOTS];
    uint32_t slot_count[MCP_SUB_SLOTS];
    int64_t  last_seen;
} mcp_bucket_t;

static mcp_bucket_t    mcp_buckets[MCP_BUCKET_CAP];
static pthread_mutex_t g_mcp_rate_limit_mutex = PTHREAD_MUTEX_INITIALIZER;

static uint32_t
mcp_bucket_sum_and_prune(mcp_bucket_t* b, int64_t now_epoch)
{
    uint32_t sum = 0;
    for (int s = 0; s < MCP_SUB_SLOTS; s++) {
        if (b->slot_count[s] > 0) {
            if ((now_epoch - b->slot_epoch[s]) < MCP_SUB_SLOTS) {
                sum += b->slot_count[s];
            } else {
                b->slot_count[s] = 0;
                b->slot_epoch[s] = 0;
            }
        }
    }
    return sum;
}

static mcp_bucket_t*
mcp_find_or_alloc_bucket(int64_t user_id, const char* safe_ip, int64_t now, uint32_t* out_sum)
{
    int64_t  now_epoch = now / MCP_SLOT_SEC;
    int      empty_idx = -1;
    int      victim_idx = 0;
    uint32_t victim_sum = UINT32_MAX;
    bool     victim_blocked = true;

    for (int i = 0; i < MCP_BUCKET_CAP; i++) {
        mcp_bucket_t* b = &mcp_buckets[i];
        if (!b->active) {
            if (empty_idx < 0) {
                empty_idx = i;
            }
            continue;
        }

        uint32_t sum = mcp_bucket_sum_and_prune(b, now_epoch);
        if (sum == 0 && (now - b->last_seen) > RATE_LIMIT_WINDOW_SEC) {
            b->active = false;
            if (empty_idx < 0) {
                empty_idx = i;
            }
            continue;
        }

        bool match = (user_id > 0)
                         ? (b->user_id == user_id)
                         : (b->user_id == 0 && strncmp(b->ip, safe_ip, sizeof(b->ip) - 1) == 0);
        if (match) {
            *out_sum = sum;
            return b;
        }

        uint32_t b_limit = (b->user_id > 0) ? MCP_RATE_MAX_PER_MIN : MCP_UNAUTH_RATE_MAX_PER_MIN;
        bool     b_blocked = (sum >= b_limit);
        if (i == 0 || !mcp_buckets[victim_idx].active || (!b_blocked && victim_blocked) ||
            (b_blocked == victim_blocked &&
             (sum < victim_sum ||
              (sum == victim_sum && b->last_seen < mcp_buckets[victim_idx].last_seen)))) {
            victim_idx = i;
            victim_sum = sum;
            victim_blocked = b_blocked;
        }
    }

    int           slot = (empty_idx >= 0) ? empty_idx : victim_idx;
    mcp_bucket_t* target = &mcp_buckets[slot];
    memset(target, 0, sizeof(*target));
    target->active = true;
    target->user_id = (user_id > 0) ? user_id : 0;
    if (user_id <= 0) {
        snprintf(target->ip, sizeof(target->ip), "%s", safe_ip);
    }
    target->last_seen = now;
    *out_sum = 0;
    return target;
}

static void
mcp_send_rate_limited(csilk_ctx_t* c)
{
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "jsonrpc", "2.0");
    csilk_json_add_number(resp, "id", 0);
    csilk_json_t* er = csilk_json_object();
    csilk_json_add_number(er, "code", -32005);
    csilk_json_add_string(er, "message", "rate limited: too many MCP requests");
    csilk_json_add_object(resp, "error", er);
    csilk_ctx_set_header(c, "Retry-After", "60");
    csilk_json(c, CSILK_STATUS_TOO_MANY_REQUESTS, resp);
    csilk_abort(c);
}

void
mcp_rate_limit_middleware(csilk_ctx_t* c)
{
    const char* path = csilk_ctx_get_path(c);
    if (!path || strcmp(path, "/mcp") != 0) {
        csilk_next(c);
        return;
    }

    int64_t user_id = jwt_get_user_id(c);
    char    safe_ip[64];
    rate_limit_effective_ip(c, safe_ip, sizeof(safe_ip));
    int64_t  now = monotonic_now_sec();
    int64_t  now_epoch = now / MCP_SLOT_SEC;
    uint32_t limit = (user_id > 0) ? MCP_RATE_MAX_PER_MIN : MCP_UNAUTH_RATE_MAX_PER_MIN;

    pthread_mutex_lock(&g_mcp_rate_limit_mutex);
    uint32_t      matches = 0;
    mcp_bucket_t* b = mcp_find_or_alloc_bucket(user_id, safe_ip, now, &matches);
    b->last_seen = now;

    if (matches >= limit) {
        pthread_mutex_unlock(&g_mcp_rate_limit_mutex);
        mcp_send_rate_limited(c);
        return;
    }

    int slot = (int)(now_epoch % MCP_SUB_SLOTS);
    if (b->slot_epoch[slot] != now_epoch) {
        b->slot_epoch[slot] = now_epoch;
        b->slot_count[slot] = 0;
    }
    b->slot_count[slot]++;
    pthread_mutex_unlock(&g_mcp_rate_limit_mutex);

    csilk_next(c);
}
