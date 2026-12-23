#pragma once
#include "csilk/csilk.h"
#include "services/ai/policy/risk.h"
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @enum ai_confirmation_status_t
 * @brief Confirmation token verification result status codes
 */
typedef enum {
    AI_CONFIRM_OK = 0,                 /**< verification succeeded and atomically consumed (Single-use consumed) */
    AI_CONFIRM_ERR_FORMAT = -1,        /**< token format invalid or parse error */
    AI_CONFIRM_ERR_EXPIRED = -2,       /**< token expired (Expired) */
    AI_CONFIRM_ERR_USER_MISMATCH = -3, /**< user identity mismatch (Modified User / unauthorized) */
    AI_CONFIRM_ERR_TOOL_MISMATCH = -4, /**< tool name mismatch (Modified Tool) */
    AI_CONFIRM_ERR_ARGS_MISMATCH = -5, /**< confirmation arguments mismatch with proposal (Modified Argument / tampering) */
    AI_CONFIRM_ERR_REPLAY = -6,        /**< token already used or replay detected (Replay / Double Execution) */
    AI_CONFIRM_ERR_SIGNATURE = -7, /**< signature verification failed or wrong key (Forged Signature / Wrong Secret) */
    AI_CONFIRM_ERR_SESSION_MISMATCH =
        -8                         /**< session ID mismatch (Cross-session replay / Session Mismatch) */
} ai_confirmation_status_t;

/**
 * @struct ai_confirmation_params_t
 * @brief Full context bound to a confirmation token
 */
typedef struct {
    int64_t         user_id;    /**< authorized user ID */
    int64_t         session_id; /**< session / conversation stream ID */
    const char*     tool_name;  /**< authorized target tool name */
    const char*     args_hash;  /**< SHA-256 hash of proposed arguments */
    ai_risk_level_t risk;       /**< assessed risk level */
    int64_t         timestamp;  /**< creation timestamp */
    int64_t         expiration; /**< expiration timestamp */
    const char*     nonce;      /**< unique random Nonce anti-replay identifier */
} ai_confirmation_params_t;

typedef struct {
    char        draft_id[64];
    char        action_name[64];
    char*       summary;
    char*       payload_json;
    bool        requires_confirmation;
    const char* warning_message;
    char        draft_token[512];
} ai_confirmation_draft_t;

/**
 * @brief Dynamically set or reload the AI Policy signing key (for runtime config injection or tests)
 */
void ai_confirmation_set_secret(const char* secret);

/**
 * @brief Reset the in-memory Nonce cache (for unit test state reset)
 */
void ai_confirmation_reset_nonce_cache(void);

/**
 * @brief Get the currently effective signing key (prefers PICO_AGENT_AI_SECRET / PICO_AGENT_JWT_SECRET env vars, then config)
 */
const char* ai_confirmation_get_secret(void);

/**
 * @brief Compute the canonical SHA-256 hash of a JSON arguments object (excludes temporary token fields and sorts keys)
 *
 * @param args arguments JSON object
 * @param out_hash output 64-byte hex hash buffer (at least 65 bytes)
 * @param out_hash_sz buffer size
 */
void ai_confirmation_hash_args(const csilk_json_t* args, char* out_hash, size_t out_hash_sz);

/**
 * @brief Generate a tamper-proof, anti-replay confirmation Token bound to all factors
 *
 * Bound factors: user_id, session_id, tool, arguments hash, risk, timestamp, nonce, expiration.
 *
 * @param user_id user ID
 * @param session_id session ID
 * @param tool_name target execution tool name
 * @param args proposed arguments object
 * @param risk risk level
 * @param ttl_seconds lifetime in seconds (default 300)
 * @return heap-allocated Token string (caller frees)
 */
char* ai_confirmation_create_bound_token(int64_t             user_id,
                                         int64_t             session_id,
                                         const char*         tool_name,
                                         const csilk_json_t* args,
                                         ai_risk_level_t     risk,
                                         int                 ttl_seconds);

/**
 * @brief Verify and atomically consume a confirmation Token once (Single-use & Anti-replay)
 *
 * Performs constant-time HMAC signature comparison and full checks on user, tool, args_hash,
 * expiration and nonce. On success marks the Nonce consumed immediately; any second use or replay is blocked.
 *
 * @param user_id current calling user ID
 * @param session_id current session ID
 * @param tool_name current executing tool name
 * @param args submitted execution arguments object
 * @param token draft_token returned by the client
 * @return status code, AI_CONFIRM_OK (0) on success, corresponding negative status code on failure
 */
ai_confirmation_status_t ai_confirmation_verify_and_consume(int64_t             user_id,
                                                            int64_t             session_id,
                                                            const char*         tool_name,
                                                            const csilk_json_t* args,
                                                            const char*         token);

/**
 * @brief Compute a deterministic SHA-256 composite hash over an array of compound operation actions
 *
 * Iterates over every action object in actions_array, computes its canonical hash and composites them
 * in array order into a global hash.
 *
 * @param actions_array actions JSON array
 * @param out_hash output 64-byte hex hash buffer (at least 65 bytes)
 * @param out_hash_sz buffer size
 */
void ai_confirmation_hash_batch_actions(const csilk_json_t* actions_array,
                                        char*               out_hash,
                                        size_t              out_hash_sz);

/**
 * @brief Generate a tamper-proof, anti-replay confirmation Token for batch operations (mf_batch_v1)
 *
 * @param user_id user ID
 * @param session_id session ID (pass 0 if none)
 * @param actions_array proposed actions JSON array
 * @param risk assessed risk level
 * @param ttl_seconds lifetime in seconds (default 300)
 * @return char* heap-allocated Token string (caller frees)
 */
char* ai_confirmation_create_batch_token(int64_t             user_id,
                                         int64_t             session_id,
                                         const csilk_json_t* actions_array,
                                         ai_risk_level_t     risk,
                                         int                 ttl_seconds);

/**
 * @brief Verify and atomically consume a batch operation confirmation Token once
 *
 * Verifies signature, expiration, user isolation, composite action hash match, and atomically consumes
 * the anti-replay Nonce.
 *
 * @param user_id current calling user ID
 * @param session_id current session ID (pass 0 if none)
 * @param actions_array client-submitted actions JSON array
 * @param token draft_token returned by the client
 * @return ai_confirmation_status_t AI_CONFIRM_OK (0) on success, error code on failure
 */
ai_confirmation_status_t ai_confirmation_verify_and_consume_batch(int64_t             user_id,
                                                                  int64_t             session_id,
                                                                  const csilk_json_t* actions_array,
                                                                  const char*         token);

/**
 * @brief Convert a confirmation status code into a human-readable error description
 */
const char* ai_confirmation_strerror(ai_confirmation_status_t status);

/**
 * @brief Atomically consume a generic-scope anti-replay Nonce (for cross-module reuse of ai_consumed_nonces such as IM one-time bind codes)
 */
ai_confirmation_status_t
ai_confirmation_consume_custom_nonce(const char* nonce, int64_t user_id, int64_t expiration);

/**
 * @brief Constant-time memory comparison function (defends against side-channel timing attacks)
 *
 * @param a memory block A
 * @param b memory block B
 * @param len comparison length
 * @return 0 if completely identical, non-zero otherwise
 */
int ai_confirmation_constant_time_memcmp(const void* a, const void* b, size_t len);

/**
 * @brief Generate an execution draft requiring user confirmation
 */
ai_confirmation_draft_t* ai_confirmation_draft_create(const char* action_name,
                                                      const char* summary,
                                                      const char* payload_json,
                                                      const char* warning);

/**
 * @brief Free confirmation draft memory
 */
void ai_confirmation_draft_free(ai_confirmation_draft_t* draft);

/**
 * @brief Serialize a draft into a standard JSON string
 */
char* ai_confirmation_draft_to_json(const ai_confirmation_draft_t* draft);

/**
 * @brief Compatibility interface: create a confirmation Token
 */
char* ai_confirmation_create_token(int64_t user_id, double amount, const char* a, const char* b);

/**
 * @brief Compatibility interface: verify a confirmation Token
 */
int ai_confirmation_verify_token(
    int64_t user_id, double amount, const char* a, const char* b, const char* token);

#ifdef __cplusplus
}
#endif
