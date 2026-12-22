#include "services/ai/policy/confirmation.h"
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

    /* 1. 检验 token 前缀结构 */
    if (strncmp(token, "mf_v2.", 6) != 0) {
        /* 非 v2 格式令牌一律拒绝：老版本无 HMAC 签名、无防重放能力，
           且双向调用会形成无限递归（verify_and_consume ↔ verify_token），
           legacy 兼容分支已移除，legacy 令牌直接返回 FORMAT 错。 */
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

    /* 2. 恒定时间签名验证 (Constant-time comparison) */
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

    /* 3. 解析载荷字段: v2|uid|session_id|tool|args_hash|risk|timestamp|nonce|exp */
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

    /* 4. 过期校验 (Expiration) */
    int64_t now = (int64_t)time(NULL);
    if (tok_exp <= now) {
        return AI_CONFIRM_ERR_EXPIRED;
    }

    /* 5. 用户身份隔离校验 (User isolation) */
    if (tok_uid != user_id) {
        return AI_CONFIRM_ERR_USER_MISMATCH;
    }

    /* 5b. 会话强绑定校验 (Session isolation) */
    if (tok_sid != session_id) {
        return AI_CONFIRM_ERR_SESSION_MISMATCH;
    }

    /* 6. 工具绑定校验 (Tool binding) */
    if (strcmp(tok_tool, tool_name) != 0) {
        return AI_CONFIRM_ERR_TOOL_MISMATCH;
    }

    /* 7. 参数哈希防篡改校验 (Arguments tamper-proofing) */
    char cur_hash[65];
    ai_confirmation_hash_args(args, cur_hash, sizeof(cur_hash));
    if (ai_confirmation_constant_time_memcmp(tok_hash, cur_hash, 64) != 0) {
        return AI_CONFIRM_ERR_ARGS_MISMATCH;
    }

    /* 8. 防重放校验与原子消费 (Anti-replay single-use check) */
    return consume_nonce_atomic(tok_nonce, tok_uid, tok_exp, now);
}

void
ai_confirmation_hash_batch_actions(const csilk_json_t* actions_array,
                                   char*               out_hash,
                                   size_t              out_hash_sz)
{
    if (!out_hash || out_hash_sz < 65) {
        return;
    }
    if (!actions_array || !csilk_json_is_array(actions_array)) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }

    size_t n = csilk_json_array_size(actions_array);
    if (n == 0) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }

    /* 每个动作项计算 64 字节十六进制哈希，项之间用 ':' 拼接，总长度为 65 * n */
    size_t buf_sz = n * 65 + 1;
    char*  concat_buf = (char*)malloc(buf_sz);
    if (!concat_buf) {
        strncpy(out_hash,
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                out_hash_sz - 1);
        out_hash[64] = '\0';
        return;
    }
    concat_buf[0] = '\0';

    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* item = csilk_json_array_get(actions_array, i);
        char                item_hash[65] = {0};
        ai_confirmation_hash_args(item, item_hash, sizeof(item_hash));
        if (i > 0) {
            strcat(concat_buf, ":");
        }
        strcat(concat_buf, item_hash);
    }

    unsigned char md[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char*)concat_buf, strlen(concat_buf), md);
    free(concat_buf);

    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        out_hash[i * 2] = hex[md[i] >> 4];
        out_hash[i * 2 + 1] = hex[md[i] & 0xf];
    }
    out_hash[64] = '\0';
}

char*
ai_confirmation_create_batch_token(int64_t             user_id,
                                   int64_t             session_id,
                                   const csilk_json_t* actions_array,
                                   ai_risk_level_t     risk,
                                   int                 ttl_seconds)
{
    if (!actions_array) {
        return NULL;
    }
    if (ttl_seconds == 0) {
        ttl_seconds = DEFAULT_TTL_SEC;
    }

    int64_t now = (int64_t)time(NULL);
    int64_t exp = now + ttl_seconds;

    char batch_hash[65] = {0};
    ai_confirmation_hash_batch_actions(actions_array, batch_hash, sizeof(batch_hash));

    /* 生成随机高熵 Nonce */
    char nonce[40];
    if (generate_nonce_csprng(now, nonce, sizeof(nonce)) != 0) {
        return NULL;
    }

    /* 规范载荷字符串: batch_v1|%lld|%lld|%s|%d|%lld|%s|%lld */
    char canonical[512];
    snprintf(canonical,
             sizeof(canonical),
             "batch_v1|%lld|%lld|%s|%d|%lld|%s|%lld",
             (long long)user_id,
             (long long)session_id,
             batch_hash,
             (int)risk,
             (long long)now,
             nonce,
             (long long)exp);

    const char* secret = ai_confirmation_get_secret();
    if (!secret || secret[0] == '\0') {
        return NULL;
    }
    char mac[SHA256_DIGEST_LENGTH * 2 + 1];
    if (!compute_hmac_hex(canonical, secret, mac, sizeof(mac))) {
        return NULL;
    }

    /* 返回格式: mf_batch_v1.<canonical>.<mac> */
    size_t out_sz = strlen(canonical) + strlen(mac) + 32;
    char*  token = (char*)malloc(out_sz);
    if (!token) {
        return NULL;
    }
    snprintf(token, out_sz, "mf_batch_v1.%s.%s", canonical, mac);
    return token;
}

ai_confirmation_status_t
ai_confirmation_verify_and_consume_batch(int64_t             user_id,
                                         int64_t             session_id,
                                         const csilk_json_t* actions_array,
                                         const char*         token)
{
    if (!token || !token[0] || !actions_array) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    /* 1. 检验 token 前缀结构 (mf_batch_v1.) */
    if (strncmp(token, "mf_batch_v1.", 12) != 0) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    const char* payload_start = token + 12;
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

    /* 2. 恒定时间签名验证 (Constant-time comparison) */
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

    /* 3. 解析载荷字段: batch_v1|uid|sid|batch_hash|risk|timestamp|nonce|exp */
    int64_t tok_uid = 0, tok_sid = 0, tok_ts = 0, tok_exp = 0;
    char    tok_hash[65] = {0}, tok_nonce[64] = {0};
    int     tok_risk = 0;

    int parsed = sscanf(canonical,
                        "batch_v1|%" SCNd64 "|%" SCNd64 "|%64[^|]|%d|%" SCNd64 "|%63[^|]|%" SCNd64,
                        &tok_uid,
                        &tok_sid,
                        tok_hash,
                        &tok_risk,
                        &tok_ts,
                        tok_nonce,
                        &tok_exp);
    if (parsed != 7) {
        return AI_CONFIRM_ERR_FORMAT;
    }

    /* 4. 过期校验 (Expiration) */
    int64_t now = (int64_t)time(NULL);
    if (tok_exp <= now) {
        return AI_CONFIRM_ERR_EXPIRED;
    }

    /* 5. 用户身份隔离校验 (User isolation) */
    if (tok_uid != user_id) {
        return AI_CONFIRM_ERR_USER_MISMATCH;
    }

    /* 5b. 会话强绑定校验 (Session isolation) */
    if (tok_sid != session_id) {
        return AI_CONFIRM_ERR_SESSION_MISMATCH;
    }

    /* 6. 复合动作哈希防篡改校验 (Batch actions tamper-proofing) */
    char cur_hash[65] = {0};
    ai_confirmation_hash_batch_actions(actions_array, cur_hash, sizeof(cur_hash));
    if (ai_confirmation_constant_time_memcmp(tok_hash, cur_hash, 64) != 0) {
        return AI_CONFIRM_ERR_ARGS_MISMATCH;
    }

    /* 7. 防重放校验与原子消费 */
    return consume_nonce_atomic(tok_nonce, tok_uid, tok_exp, now);
}

const char*
ai_confirmation_strerror(ai_confirmation_status_t status)
{
    switch (status) {
    case AI_CONFIRM_OK:
        return "确认合法有效";
    case AI_CONFIRM_ERR_FORMAT:
        return "确认令牌格式非法或解析错误";
    case AI_CONFIRM_ERR_EXPIRED:
        return "确认令牌已过期，请重新发起拟录入草案";
    case AI_CONFIRM_ERR_USER_MISMATCH:
        return "用户身份不匹配，禁止跨用户确认或越权使用令牌";
    case AI_CONFIRM_ERR_TOOL_MISMATCH:
        return "操作工具不匹配，禁止移花接木使用不同操作的确认令牌";
    case AI_CONFIRM_ERR_ARGS_MISMATCH:
        return "确认执行参数与拟录入草案不一致，检测到金额或字段篡改";
    case AI_CONFIRM_ERR_REPLAY:
        return "确认令牌已被使用，禁止二次重复执行或重放攻击";
    case AI_CONFIRM_ERR_SIGNATURE:
        return "确认令牌签名校验失败或防伪密钥错误";
    case AI_CONFIRM_ERR_SESSION_MISMATCH:
        return "会话上下文不匹配，禁止跨会话使用确认令牌";
    default:
        return "未知确认错误";
    }
}

/* 兼容老版本接口 */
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
    /* 老版本兼容接口：仅接受本接口（create_token）签发的 v2 令牌。
       注意：本函数是 verify_and_consume 的单向包装，不得被 verify_and_consume
       反向调用（曾导致无限递归崩溃）。非 v2 前缀令牌在此直接判非法。 */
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
    csilk_json_add_string(obj, "summary", draft->summary ? draft->summary : "高风险操作确认");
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
