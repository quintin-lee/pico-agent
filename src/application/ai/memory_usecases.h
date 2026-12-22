/**
 * @file memory_usecases.h
 * @brief AI 长期记忆与向量索引应用层用例（统一收口 HTTP 与 AI Tool 权限、校验、去重与 Outbox）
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
    int64_t     ledger_id;
    const char* kind;
    const char* memory_key;
    const char* title;
    const char* content;
    const char* source;             /**< "user" | "ai" */
    int         pinned;             /**< -1=保留/默认0, 0=否, 1=是 */
    int         enabled;            /**< -1=保留/默认1, 0=否, 1=是 */
    int         locked;             /**< -1=保留/默认0, 0=否, 1=是 */
    const char* expires_at;         /**< 可选 YYYY-MM-DD */
    int64_t     source_session_id;  /**< 可选来源会话 ID */
    int         privacy_mode;       /**< ai_privacy_mode_t */
    const char* linked_entity_type; /**< 可选: asset | account | category | ledger */
    int64_t     linked_entity_id;   /**< >0 时绑定业务实体 */
} mf_memory_save_cmd_t;

typedef struct {
    int64_t     user_id;
    int64_t     id;
    int64_t     ledger_id;          /**< <0 保持原值, >=0 更新 */
    const char* kind;               /**< NULL 保持原值 */
    const char* title;              /**< NULL 保持原值 */
    const char* content;            /**< NULL 保持原值 */
    int         pinned;             /**< <0 保持原值 */
    int         enabled;            /**< <0 保持原值 */
    int         locked;             /**< <0 保持原值 */
    const char* status;             /**< NULL 保持原值 */
    const char* expires_at;         /**< NULL 保持原值, "" 配合 clear_expires_at 清空 */
    bool        clear_expires_at;   /**< true 时清空 expires_at */
    const char* linked_entity_type; /**< NULL 保持原值 */
    int64_t     linked_entity_id;   /**< >0 且 type 非空时更新 */
    bool        clear_link;         /**< true 时清空实体关联 */
} mf_memory_update_cmd_t;

int mf_memory_usecase_list(csilk_db_pool_t*          pool,
                           int64_t        user_id,
                           int64_t        ledger_id,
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
                                    int64_t     ledger_id,
                                    const char* memory_key,
                                    int64_t*    out_deleted_id,
                                    int*        out_code,
                                    char*       out_msg,
                                    size_t      msg_sz);

int mf_memory_usecase_delete_by_key_ex(csilk_db_pool_t*          pool,
                                       int64_t        user_id,
                                       int64_t        ledger_id,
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
 * @brief AI 写入记忆时的向量语义去重（仅匹配 active 且未过期记忆）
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
 * @brief 无向量库时的词法相似度去重兜底（仅匹配同用户同账本同 kind 的 active 未过期记忆）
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
 * @brief 将 ai_config_t.vector 脱敏序列化为前端展示 JSON（供 GET /api/settings/ai 调用）
 */
csilk_json_t* mf_memory_usecase_vector_settings_json(const ai_config_t* cfg);

/**
 * @brief 将 ai_config_t.vector 完整序列化为持久化 JSON 对象（含密钥，仅用于内部落库）
 */
csilk_json_t* mf_memory_usecase_vector_serialize_raw(const ai_config_t* cfg);

/**
 * @brief 从 PUT /api/settings/ai 请求体解析并校验 vector 配置（保留未修改密钥）
 */
int mf_memory_usecase_vector_settings_apply(ai_config_t*        cfg,
                                            const csilk_json_t* body,
                                            char*               out_err,
                                            size_t              err_sz);

/**
 * @brief 在已开启的记忆事务内同步写入 Outbox（供 lifecycle 用例复用）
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
 * @brief 执行用户长期记忆衰减归档、超时候选清理与相似记忆自动合并
 */
int mf_memory_usecase_consolidate(csilk_db_pool_t*          pool,
                                  int64_t        user_id,
                                  bool           dry_run,
                                  csilk_json_t** out_data,
                                  int*           out_code,
                                  char*          out_msg,
                                  size_t         msg_sz);

/**
 * @brief 后台周期维护入口：每 24 小时节流扫描活跃/候选用户并执行一次衰减与合并
 */
void mf_memory_usecase_run_scheduled_consolidation(csilk_db_pool_t* pool);

#ifdef __cplusplus
}
#endif
