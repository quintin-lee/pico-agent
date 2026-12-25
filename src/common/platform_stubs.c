/**
 * @file platform_stubs.c
 * @brief Stub implementations for missing platform symbols in pico-agent
 *
 * These functions depend on symbols not yet compiled into the prebuilt csilk-ai library;
 * minimal linkable stubs are provided here for gradual replacement later.
 */

#include "common/db.h"
#include "csilk/drivers/ai/skill.h"
#include "domain/notification/repository.h"
#include "domain/notification/entity.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

/* ── csilk OOM test symbol stubs ───────────────────────────────────────
 * The sibling repo's csilk/build is built with ENABLE_OOM_TEST=ON, so
 * libcsilk-runtime.so references g_oom_count / g_oom_fail_after, but the corresponding
 * dynamic base library does not export them. This executable exports symbols via -Wl,-E
 * and providing definitions here satisfies dynamic linking; fail_after = -1 disables OOM injection.
 * If later linked against the static csilk package (whose base defines both symbols),
 * disable this block via the PICO_AGENT_OOM_STUB macro to avoid duplicate definitions.
 */
#ifndef PICO_AGENT_OOM_STUB_OFF
/* weak: when static csilk base already has a strong definition the linker picks it automatically, no duplicate */
__attribute__((weak)) _Atomic int g_oom_count      = 0;
__attribute__((weak)) _Atomic int g_oom_fail_after = -1;
#endif

/* ── notification repository stubs (pico-agent does not implement notifications yet) ── */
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
                                  int64_t /*user_id*/)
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

/* ── csilk-ai skill weak stubs (only used if library omits them) ── */
__attribute__((weak)) csilk_ai_skill_t*
csilk_ai_skill_new(const csilk_skill_meta_t* meta,
                   csilk_skill_backend_t     backend,
                   csilk_skill_load_fn       load,
                   void*                     user_data)
{
    (void)meta;
    (void)backend;
    (void)load;
    (void)user_data;
    return NULL;
}

__attribute__((weak)) int
csilk_ai_skill_set_exec_cfg(csilk_ai_skill_t* sk, const csilk_skill_exec_cfg_t* cfg)
{
    (void)sk;
    (void)cfg;
    return -1;
}

__attribute__((weak)) int
csilk_skill_exec_local(csilk_ai_skill_t* sk,
                       const char*       path,
                       const char*       args,
                       int               timeout_ms,
                       char**            out_result)
{
    (void)sk;
    (void)path;
    (void)args;
    (void)timeout_ms;
    if (out_result) {
        *out_result = NULL;
    }
    return -1;
}

__attribute__((weak)) void
csilk_ai_skill_free(csilk_ai_skill_t* sk)
{
    (void)sk;
}
