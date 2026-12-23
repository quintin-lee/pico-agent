/**
 * @file memory_usecases.h
 * @brief AI long-term memory and vector index application-layer use cases (unified handling of HTTP and AI Tool permissions, validation, deduplication and Outbox)
 */
#pragma once
#include "common/pool_fwd.h"

#include "common/ai_config.h"
#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MF_AI_MEMORY_MAX_PER_USER 100

typedef struct {
    int64_t     user_id;
    const char* kind;
    const char* memory_key;
    const char* title;
    const char* content;
    const char* source;             /**< "user" | "ai" */
    int         pinned;             /**< -1=keep/default 0, 0=no, 1=yes */
    int         enabled;            /**< -1=keep/default 1, 0=no, 1=yes */
    int         locked;             /**< -1=keep/default 0, 0=no, 1=yes */
    const char* expires_at;         /**< optional YYYY-MM-DD */
    int64_t     source_session_id;  /**< optional source session ID */
    int         privacy_mode;       /**< ai_privacy_mode_t */
    const char* linked_entity_type; /**< optional: file | project | task */
    int64_t     linked_entity_id;   /**< bind business entity when >0 */
} mf_memory_save_cmd_t;

typedef struct {
    int64_t     user_id;
    int64_t     id;
    const char* kind;               /**< NULL keeps original value */
    const char* title;              /**< NULL keeps original value */
    const char* content;            /**< NULL keeps original value */
    int         pinned;             /**< <0 keeps original value */
    int         enabled;            /**< <0 keeps original value */
    int         locked;             /**< <0 keeps original value */
    const char* status;             /**< NULL keeps original value */
    const char* expires_at;         /**< NULL keeps original value, "" with clear_expires_at clears it */
    bool        clear_expires_at;   /**< true clears expires_at */
    const char* linked_entity_type; /**< NULL keeps original value */
    int64_t     linked_entity_id;   /**< update when >0 and type is non-empty */
    bool        clear_link;         /**< true clears entity association */
} mf_memory_update_cmd_t;

int mf_memory_usecase_list(csilk_db_pool_t*          pool,
                           int64_t        user_id,
                           const char*    kind,
                           const char*    status,
                           const char*    source,
                           bool           include_disabled,
                           bool           include_expired,
                           csilk_json_t** out_data,
                           int*           out_code,
                           char*          out_msg,
                           size_t         msg_sz);

int mf_memory_usecase_save(csilk_db_pool_t*                       pool,
                           const mf_memory_save_cmd_t* cmd,
                           csilk_json_t**              out_data,
                           int*                        out_code,
                           char*                       out_msg,
                           size_t                      msg_sz);

int mf_memory_usecase_update(csilk_db_pool_t*                         pool,
                             const mf_memory_update_cmd_t* cmd,
                             csilk_json_t**                out_data,
                             int*                          out_code,
                             char*                         out_msg,
                             size_t                        msg_sz);

int mf_memory_usecase_delete(
    csilk_db_pool_t* pool, int64_t user_id, int64_t id, int* out_code, char* out_msg, size_t msg_sz);

int mf_memory_usecase_delete_ex(csilk_db_pool_t*          pool,
                                int64_t        user_id,
                                int64_t        id,
                                bool           from_ai,
                                csilk_json_t** out_previous,
                                int*           out_code,
                                char*          out_msg,
                                size_t         msg_sz);

int mf_memory_usecase_delete_by_key(csilk_db_pool_t*       pool,
                                    int64_t     user_id,
                                    const char* memory_key,
                                    int64_t*    out_deleted_id,
                                    int*        out_code,
                                    char*       out_msg,
                                    size_t      msg_sz);

int mf_memory_usecase_delete_by_key_ex(csilk_db_pool_t*          pool,
                                       int64_t        user_id,
                                       const char*    memory_key,
                                       bool           from_ai,
                                       int64_t*       out_deleted_id,
                                       csilk_json_t** out_previous,
                                       int*           out_code,
                                       char*          out_msg,
                                       size_t         msg_sz);

int mf_memory_usecase_vector_status(csilk_db_pool_t*          pool,
                                    int64_t        user_id,
                                    csilk_json_t** out_data,
                                    int*           out_code,
                                    char*          out_msg,
                                    size_t         msg_sz);

int mf_memory_usecase_vector_reindex(csilk_db_pool_t*          pool,
                                     int64_t        user_id,
                                     csilk_json_t** out_data,
                                     int*           out_code,
                                     char*          out_msg,
                                     size_t         msg_sz);

int mf_memory_usecase_vector_test(
    const csilk_json_t* body, csilk_json_t** out_data, int* out_code, char* out_msg, size_t msg_sz);

int mf_memory_usecase_vector_retry_failed(csilk_db_pool_t*          pool,
                                          int64_t        user_id,
                                          csilk_json_t** out_data,
                                          int*           out_code,
                                          char*          out_msg,
                                          size_t         msg_sz);

int mf_memory_usecase_vector_reset_collection(
    csilk_db_pool_t* pool, csilk_json_t** out_data, int* out_code, char* out_msg, size_t msg_sz);

/**
 * @brief Vector semantic deduplication when AI writes memory (matches only active, non-expired memories)
 */
void mf_memory_vector_try_dedup(csilk_db_pool_t*                       pool,
                                const mf_memory_save_cmd_t* cmd,
                                const char*                 clean_title,
                                const char*                 clean_content,
                                char*                       norm_key,
                                size_t                      norm_key_sz,
                                csilk_json_t**              io_existing,
                                bool*                       out_dedup_merged,
                                csilk_json_t**              out_similar_arr);

/**
 * @brief Lexical similarity deduplication fallback when no vector store is configured (matches only active, non-expired memories of the same user and kind)
 */
void mf_memory_lexical_try_dedup(csilk_db_pool_t*                       pool,
                                 const mf_memory_save_cmd_t* cmd,
                                 const char*                 clean_title,
                                 const char*                 clean_content,
                                 char*                       norm_key,
                                 size_t                      norm_key_sz,
                                 csilk_json_t**              io_existing,
                                 bool*                       out_dedup_merged,
                                 csilk_json_t**              out_similar_arr);

/**
 * @brief Serialize ai_config_t.vector with secrets redacted as JSON for frontend display (used by GET /api/settings/ai)
 */
csilk_json_t* mf_memory_usecase_vector_settings_json(const ai_config_t* cfg);

/**
 * @brief Serialize ai_config_t.vector in full as a persistent JSON object (includes secrets, internal persistence only)
 */
csilk_json_t* mf_memory_usecase_vector_serialize_raw(const ai_config_t* cfg);

/**
 * @brief Parse and validate vector config from PUT /api/settings/ai request body (preserves unchanged secrets)
 */
int mf_memory_usecase_vector_settings_apply(ai_config_t*        cfg,
                                            const csilk_json_t* body,
                                            char*               out_err,
                                            size_t              err_sz);

/**
 * @brief Synchronously enqueue an Outbox entry within an already-open memory transaction (reused by lifecycle use cases)
 */
void mf_memory_usecase_enqueue_sync_in_tx(csilk_db_pool_t* pool, int64_t user_id, const csilk_json_t* row);

int mf_memory_usecase_approve(csilk_db_pool_t*          pool,
                              int64_t        user_id,
                              int64_t        id,
                              csilk_json_t** out_data,
                              int*           out_code,
                              char*          out_msg,
                              size_t         msg_sz);

int mf_memory_usecase_restore(csilk_db_pool_t*          pool,
                              int64_t        user_id,
                              int64_t        id,
                              csilk_json_t** out_data,
                              int*           out_code,
                              char*          out_msg,
                              size_t         msg_sz);

int mf_memory_usecase_batch(csilk_db_pool_t*               pool,
                            int64_t             user_id,
                            const csilk_json_t* ids_arr,
                            const char*         action,
                            csilk_json_t**      out_data,
                            int*                out_code,
                            char*               out_msg,
                            size_t              msg_sz);

int mf_memory_usecase_export(csilk_db_pool_t*          pool,
                             int64_t        user_id,
                             const char*    format,
                             csilk_json_t** out_json,
                             char**         out_markdown,
                             int*           out_code,
                             char*          out_msg,
                             size_t         msg_sz);

int mf_memory_usecase_import(csilk_db_pool_t*               pool,
                             int64_t             user_id,
                             const csilk_json_t* memories_arr,
                             const char*         conflict_mode,
                             csilk_json_t**      out_data,
                             int*                out_code,
                             char*               out_msg,
                             size_t              msg_sz);

int mf_memory_usecase_distill_session(csilk_db_pool_t*          pool,
                                      int64_t        user_id,
                                      int64_t        session_id,
                                      csilk_json_t** out_data,
                                      int*           out_code,
                                      char*          out_msg,
                                      size_t         msg_sz);

int mf_memory_usecase_check_stale(csilk_db_pool_t*          pool,
                                  int64_t        user_id,
                                  csilk_json_t** out_data,
                                  int*           out_code,
                                  char*          out_msg,
                                  size_t         msg_sz);

/**
 * @brief Run user long-term memory decay archiving, expired candidate cleanup and similar-memory auto-merge
 */
int mf_memory_usecase_consolidate(csilk_db_pool_t*          pool,
                                  int64_t        user_id,
                                  bool           dry_run,
                                  csilk_json_t** out_data,
                                  int*           out_code,
                                  char*          out_msg,
                                  size_t         msg_sz);

/**
 * @brief Periodic background maintenance entry: throttled scan of active/candidate users every 24 hours to run one decay and merge pass
 */
void mf_memory_usecase_run_scheduled_consolidation(csilk_db_pool_t* pool);

#ifdef __cplusplus
}
#endif
