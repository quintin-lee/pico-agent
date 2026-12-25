#include "services/ai/policy/confirmation_priv.h"
#include "common/config.h"
#include "common/db.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <pthread.h>

#define DEFAULT_TTL_SEC 300
#define MAX_NONCES 2048

static char s_custom_secret[256] = {0};
static bool s_has_custom_secret = false;

typedef struct {
    char    nonce[64];
    int64_t expiration;
} consumed_nonce_entry_t;

static consumed_nonce_entry_t s_consumed_nonces[MAX_NONCES];
static size_t                 s_nonce_count = 0;
static size_t                 s_nonce_ring = 0;
static pthread_mutex_t        s_nonce_lock = PTHREAD_MUTEX_INITIALIZER;

#include "confirmation_internal.h"

bool
confirmation_priv_compute_hmac_hex(const char* data,
                                   const char* secret,
                                   char*       out_hex,
                                   size_t      out_sz)
{
    return compute_hmac_hex(data, secret, out_hex, out_sz);
}

int
confirmation_priv_generate_nonce_csprng(int64_t now, char* out, size_t out_size)
{
    return generate_nonce_csprng(now, out, out_size);
}

ai_confirmation_status_t
confirmation_priv_consume_nonce_atomic(const char* tok_nonce,
                                       int64_t     tok_uid,
                                       int64_t     tok_exp,
                                       int64_t     now)
{
    return consume_nonce_atomic(tok_nonce, tok_uid, tok_exp, now);
}

ai_confirmation_status_t
ai_confirmation_consume_custom_nonce(const char* nonce, int64_t user_id, int64_t expiration)
{
    if (!nonce || !nonce[0] || user_id <= 0) {
        return AI_CONFIRM_ERR_FORMAT;
    }
    int64_t now = (int64_t)time(NULL);
    int64_t exp = expiration > now ? expiration : (now + 300);
    return consume_nonce_atomic(nonce, user_id, exp, now);
}

ai_confirmation_status_t
ai_confirmation_verify_and_consume(int64_t             user_id,
                                   int64_t             session_id,
                                   const char*         tool_name,
                                   const csilk_json_t* args,
                                   const char*         token)
{
    if (!token || !token[0] || !tool_name || !tool_name[0]) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    /* 1. Check the token prefix structure */
    if (strncmp(token, "mf_v2.", 6) != 0) {
        /* Reject all non-v2 format tokens: legacy versions have no HMAC signature or replay protection,
           and bidirectional calls would cause infinite recursion (verify_and_consume <-> verify_token);
           the legacy compatibility branch has been removed and legacy tokens directly return a FORMAT error. */
        (void)args;
        return AI_CONFIRM_ERR_FORMAT;
    }

    const char* payload_start = token + 6;
    const char* last_dot = strrchr(payload_start, '.');
    if (!last_dot || last_dot == payload_start) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    size_t canonical_len = (size_t)(last_dot - payload_start);
    char   canonical[512];
    if (canonical_len >= sizeof(canonical)) {
        return AI_CONFIRM_ERR_FORMAT;
    }
    memcpy(canonical, payload_start, canonical_len);
    canonical[canonical_len] = '\0';

    const char* signature = last_dot + 1;

    /* 2. Constant-time signature verification (Constant-time comparison) */
    const char* secret = ai_confirmation_get_secret();
    if (!secret || secret[0] == '\0') {
        return AI_CONFIRM_ERR_SIGNATURE;
    }
    char expected_mac[SHA256_DIGEST_LENGTH * 2 + 1];
    if (!compute_hmac_hex(canonical, secret, expected_mac, sizeof(expected_mac))) {
        return AI_CONFIRM_ERR_SIGNATURE;
    }

    size_t sig_len = strlen(signature);
    if (sig_len != strlen(expected_mac)) {
        return AI_CONFIRM_ERR_SIGNATURE;
    }
    if (ai_confirmation_constant_time_memcmp(signature, expected_mac, sig_len) != 0) {
        return AI_CONFIRM_ERR_SIGNATURE;
    }

    /* 3. Parse payload fields: v2|uid|session_id|tool|args_hash|risk|timestamp|nonce|exp */
    int64_t tok_uid = 0, tok_sid = 0, tok_ts = 0, tok_exp = 0;
    char    tok_tool[64] = {0}, tok_hash[65] = {0}, tok_nonce[64] = {0};
    int     tok_risk = 0;

    int parsed = sscanf(canonical,
                        "v2|%" SCNd64 "|%" SCNd64 "|%63[^|]|%64[^|]|%d|%" SCNd64 "|%63[^|]|%" SCNd64,
                        &tok_uid,
                        &tok_sid,
                        tok_tool,
                        tok_hash,
                        &tok_risk,
                        &tok_ts,
                        tok_nonce,
                        &tok_exp);
    if (parsed != 8) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    /* 4. Expiration check (Expiration) */
    int64_t now = (int64_t)time(NULL);
    if (tok_exp <= now) {
        return AI_CONFIRM_ERR_EXPIRED;
    }

    /* 5. User identity isolation check (User isolation) */
    if (tok_uid != user_id) {
        return AI_CONFIRM_ERR_USER_MISMATCH;
    }

    /* 5b. Strict session binding check (Session isolation) */
    if (tok_sid != session_id) {
        return AI_CONFIRM_ERR_SESSION_MISMATCH;
    }

    /* 6. Tool binding check (Tool binding) */
    if (strcmp(tok_tool, tool_name) != 0) {
        return AI_CONFIRM_ERR_TOOL_MISMATCH;
    }

    /* 7. Arguments hash tamper-proofing check (Arguments tamper-proofing) */
    char cur_hash[65];
    ai_confirmation_hash_args(args, cur_hash, sizeof(cur_hash));
    if (ai_confirmation_constant_time_memcmp(tok_hash, cur_hash, 64) != 0) {
        return AI_CONFIRM_ERR_ARGS_MISMATCH;
    }

    /* 8. Anti-replay check and atomic consumption (Anti-replay single-use check) */
    return consume_nonce_atomic(tok_nonce, tok_uid, tok_exp, now);
}

const char*
ai_confirmation_strerror(ai_confirmation_status_t status)
{
    switch (status) {
    case AI_CONFIRM_OK:
        return "Confirmed valid";
    case AI_CONFIRM_ERR_FORMAT:
        return "Confirmation token has invalid format or parse error";
    case AI_CONFIRM_ERR_EXPIRED:
        return "Confirmation token expired; please regenerate the proposal draft";
    case AI_CONFIRM_ERR_USER_MISMATCH:
        return "User identity mismatch; cross-user confirmation or unauthorized token use is forbidden";
    case AI_CONFIRM_ERR_TOOL_MISMATCH:
        return "Operation tool mismatch; reusing a confirmation token for a different operation is forbidden";
    case AI_CONFIRM_ERR_ARGS_MISMATCH:
        return "Confirmation parameters do not match the proposed draft; amount or field tampering detected";
    case AI_CONFIRM_ERR_REPLAY:
        return "Confirmation token already used; double execution or replay attack is forbidden";
    case AI_CONFIRM_ERR_SIGNATURE:
        return "Confirmation token signature check failed or secret key is wrong";
    case AI_CONFIRM_ERR_SESSION_MISMATCH:
        return "Session context mismatch; using a confirmation token across sessions is forbidden";
    default:
        return "Unknown confirmation error";
    }
}

/* Compatible with legacy interface */
char*
ai_confirmation_create_token(int64_t user_id, double amount, const char* a, const char* b)
{
    csilk_json_t* dummy = csilk_json_object();
    csilk_json_add_number(dummy, "amount", amount);
    if (a) {
        csilk_json_add_string(dummy, "param_a", a);
    }
    if (b) {
        csilk_json_add_string(dummy, "param_b", b);
    }
    char* tok =
        ai_confirmation_create_bound_token(user_id, 0, "legacy_action", dummy, AI_RISK_HIGH, 300);
    csilk_json_free(dummy);
    return tok;
}

int
ai_confirmation_verify_token(
    int64_t user_id, double amount, const char* a, const char* b, const char* token)
{
    (void)amount;
    (void)a;
    (void)b;
    /* Legacy compatibility interface: only accepts v2 tokens issued by create_token in this interface.
       Note: this function is a one-way wrapper of verify_and_consume and must not be called back by
       verify_and_consume (which previously caused infinite recursion crashes). Non-v2 prefix tokens are rejected here directly. */
    if (!token || strncmp(token, "mf_v2.", 6) != 0) {
        return 0;
    }
    csilk_json_t* dummy = csilk_json_object();
    csilk_json_add_number(dummy, "amount", amount);
    if (a) {
        csilk_json_add_string(dummy, "param_a", a);
    }
    if (b) {
        csilk_json_add_string(dummy, "param_b", b);
    }
    ai_confirmation_status_t st =
        ai_confirmation_verify_and_consume(user_id, 0, "legacy_action", dummy, token);
    csilk_json_free(dummy);
    return (st == AI_CONFIRM_OK) ? 1 : 0;
}

ai_confirmation_draft_t*
ai_confirmation_draft_create(const char* action_name,
                             const char* summary,
                             const char* payload_json,
                             const char* warning)
{
    ai_confirmation_draft_t* draft =
        (ai_confirmation_draft_t*)calloc(1, sizeof(ai_confirmation_draft_t));
    if (!draft) {
        return NULL;
    }

    snprintf(draft->draft_id, sizeof(draft->draft_id), "draft_%ld", (long)time(NULL));

    if (action_name) {
        strncpy(draft->action_name, action_name, sizeof(draft->action_name) - 1);
    }
    if (summary) {
        draft->summary = strdup(summary);
    }
    if (payload_json) {
        draft->payload_json = strdup(payload_json);
    }
    if (warning) {
        draft->warning_message = strdup(warning);
    }

    draft->requires_confirmation = true;
    return draft;
}

void
ai_confirmation_draft_free(ai_confirmation_draft_t* draft)
{
    if (!draft) {
        return;
    }
    if (draft->summary) {
        free(draft->summary);
    }
    if (draft->payload_json) {
        free(draft->payload_json);
    }
    if (draft->warning_message) {
        free((void*)draft->warning_message);
    }
    free(draft);
}

char*
ai_confirmation_draft_to_json(const ai_confirmation_draft_t* draft)
{
    if (!draft) {
        return strdup("{}");
    }

    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_bool(obj, "requires_confirmation", draft->requires_confirmation);
    csilk_json_add_string(obj, "draft_id", draft->draft_id);
    csilk_json_add_string(obj, "action_name", draft->action_name);
    csilk_json_add_string(obj, "summary", draft->summary ? draft->summary : "High-risk operation confirmation");
    csilk_json_add_string(obj, "warning", draft->warning_message ? draft->warning_message : "");
    if (draft->draft_token[0]) {
        csilk_json_add_string(obj, "draft_token", draft->draft_token);
    }

    if (draft->payload_json && draft->payload_json[0]) {
        csilk_json_t* payload = csilk_json_parse(draft->payload_json);
        if (payload) {
            csilk_json_add_object(obj, "payload", payload);
        }
    }

    size_t len = 0;
    char*  out = csilk_json_serialize(obj, &len);
    csilk_json_free(obj);
    return out ? out : strdup("{}");
}
