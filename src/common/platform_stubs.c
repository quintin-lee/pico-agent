/**
 * @file platform_stubs.c
 * @brief pico-agent 平台缺失符号的存根实现
 *
 * 这些函数在 Minefolio 中依赖已移除的金融域模块或尚未编译进
 * csilk-ai 预制库中，在此提供最小可链接存根，供后续逐步替换。
 */

#include "common/db.h"
#include "domain/notification/repository.h"
#include "domain/notification/entity.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

/* ── csilk OOM 测试符号存根 ──────────────────────────────────────────
 * 兄弟仓库的 csilk/build 以 ENABLE_OOM_TEST=ON 构建，导致
 * libcsilk-runtime.so 引用 g_oom_count / g_oom_fail_after，但对应的
 * 动态 base 库未导出这两个符号。本可执行文件通过 -Wl,-E 导出符号，
 * 在此提供定义即可满足动态链接；fail_after = -1 表示关闭 OOM 注入。
 * 若日后改为链接静态 csilk 包（其 base 已定义这两个符号），
 * 通过 PICO_AGENT_OOM_STUB 宏关闭本段定义以避免重复定义。
 */
#ifndef PICO_AGENT_OOM_STUB_OFF
/* weak: 静态 csilk base 已有强定义时由链接器自动选用，不会重复定义 */
__attribute__((weak)) _Atomic int g_oom_count      = 0;
__attribute__((weak)) _Atomic int g_oom_fail_after = -1;
#endif

/* ── 通知仓库存根（pico-agent 暂不实现通知功能） ── */
int
mf_notification_repo_create(csilk_db_pool_t* /*pool*/,
                            const mf_notification_t* /*n*/,
                            int64_t* /*out_id*/)
{
    return 0;
}

void*
mf_notification_repo_list_admin_ids(csilk_db_pool_t* /*pool*/)
{
    return NULL;
}

void*
mf_notification_repo_list_paged(csilk_db_pool_t* /*pool*/,
                                int64_t /*user_id*/,
                                int64_t /*ledger_id*/,
                                const char* /*category*/,
                                bool /*unread_only*/,
                                int64_t /*page*/,
                                int64_t /*page_size*/,
                                int64_t* /*out_total*/)
{
    return NULL;
}

int64_t
mf_notification_repo_unread_count(csilk_db_pool_t* /*pool*/,
                                  int64_t /*user_id*/,
                                  int64_t /*ledger_id*/)
{
    return 0;
}

int
mf_notification_repo_mark_read(csilk_db_pool_t* /*pool*/,
                               int64_t /*user_id*/,
                               int64_t /*id*/)
{
    return 0;
}

int
mf_notification_repo_mark_all_read(csilk_db_pool_t* /*pool*/,
                                   int64_t /*user_id*/,
                                   int64_t /*ledger_id*/,
                                   const char* /*category*/,
                                   int64_t* /*out_affected*/)
{
    return 0;
}

int
mf_notification_repo_delete(csilk_db_pool_t* /*pool*/,
                            int64_t /*user_id*/,
                            int64_t /*id*/)
{
    return 0;
}

int
mf_notification_repo_delete_read(csilk_db_pool_t* /*pool*/,
                                 int64_t /*user_id*/,
                                 int64_t /*ledger_id*/,
                                 const char* /*category*/,
                                 int64_t* /*out_affected*/)
{
    return 0;
}

int
mf_notification_repo_purge_expired(csilk_db_pool_t* /*pool*/,
                                   int /*read_days*/,
                                   int /*unread_days*/)
{
    return 0;
}

/* ── 认证仓库存根 ── */
int
mf_auth_repo_delete_user_cascade_ex(csilk_db_pool_t* /*pool*/,
                                    int64_t /*user_id*/,
                                    char* /*err_buf*/,
                                    size_t /*err_buf_size*/)
{
    return 0;
}

/* ── csilk-ai 技能存根（若库中未提供） ── */
void*
csilk_ai_skill_new(const char* name,
                   const char* script,
                   const char* exec_cfg_json)
{
    (void)name;
    (void)script;
    (void)exec_cfg_json;
    return NULL;
}

void
csilk_ai_skill_set_exec_cfg(void* sk,
                            const char* cfg_json)
{
    (void)sk;
    (void)cfg_json;
}

int
csilk_skill_exec_local(void* csk,
                       const char* script,
                       const char* args_json,
                       int flags,
                       void** out)
{
    (void)csk;
    (void)script;
    (void)args_json;
    (void)flags;
    (void)out;
    return -1;
}

void
csilk_ai_skill_free(void* sk)
{
    (void)sk;
}
