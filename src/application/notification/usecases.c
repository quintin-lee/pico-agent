#include "application/notification/usecases.h"
#include "common/db.h"
#include "domain/notification/entity.h"
#include "domain/notification/repository.h"
#include "domain/notification/rules.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int
build_entity_from_cmd(const notification_emit_cmd_t* cmd,
                      mf_notification_t*             out_entity,
                      char*                          content_buf,
                      size_t                         content_cap)
{
    if (!cmd || !out_entity || cmd->user_id <= 0 || !cmd->title || !cmd->title[0]) {
        return -1;
    }
    memset(out_entity, 0, sizeof(*out_entity));
    out_entity->user_id = cmd->user_id;
    out_entity->ledger_id = cmd->ledger_id > 0 ? cmd->ledger_id : 0;

    const char* cat = (cmd->category && mf_notification_rule_valid_category(cmd->category))
                          ? cmd->category
                          : "system";
    const char* sev = (cmd->severity && mf_notification_rule_valid_severity(cmd->severity))
                          ? cmd->severity
                          : "info";
    snprintf(out_entity->category, sizeof(out_entity->category), "%s", cat);
    snprintf(out_entity->severity, sizeof(out_entity->severity), "%s", sev);

    mf_notification_rule_sanitize_text(
        cmd->title, out_entity->title, sizeof(out_entity->title), 200);
    if (!out_entity->title[0]) {
        return -1;
    }

    if (content_buf && content_cap > 0) {
        mf_notification_rule_sanitize_text(
            cmd->content, content_buf, content_cap, MF_NOTIFICATION_CONTENT_CAP - 1);
        out_entity->content = content_buf;
    } else {
        out_entity->content = "";
    }

    if (cmd->action_url && mf_notification_rule_valid_action_url(cmd->action_url)) {
        snprintf(out_entity->action_url, sizeof(out_entity->action_url), "%s", cmd->action_url);
    }
    if (cmd->dedup_key && cmd->dedup_key[0]) {
        mf_notification_rule_sanitize_text(
            cmd->dedup_key, out_entity->dedup_key, sizeof(out_entity->dedup_key), 120);
    }
    return 0;
}

int
notification_usecase_emit(csilk_db_pool_t* pool, const notification_emit_cmd_t* cmd, int64_t* out_id)
{
    if (!pool || !cmd) {
        CSILK_LOG_W("notification_usecase_emit: missing pool or cmd");
        return -1;
    }
    char* content_buf = (char*)malloc(MF_NOTIFICATION_CONTENT_CAP);
    if (!content_buf) {
        CSILK_LOG_W("notification_usecase_emit: failed to allocate content buffer (user_id=%lld)",
                    (long long)cmd->user_id);
        return -1;
    }
    mf_notification_t entity;
    if (build_entity_from_cmd(cmd, &entity, content_buf, MF_NOTIFICATION_CONTENT_CAP) != 0) {
        CSILK_LOG_W("notification_usecase_emit: invalid command (user_id=%lld, category=%s)",
                    (long long)cmd->user_id,
                    cmd->category ? cmd->category : "");
        free(content_buf);
        return -1;
    }
    int rc = mf_notification_repo_create(pool, &entity, out_id);
    if (rc < 0) {
        CSILK_LOG_W("notification_usecase_emit: repo create failed "
                    "(user_id=%lld, ledger_id=%lld, category=%s, dedup_key=%s)",
                    (long long)entity.user_id,
                    (long long)entity.ledger_id,
                    entity.category,
                    entity.dedup_key);
    }
    free(content_buf);
    return rc;
}

int
notification_usecase_emit_admins(csilk_db_pool_t* pool, const notification_emit_cmd_t* cmd)
{
    if (!pool || !cmd || !cmd->title || !cmd->title[0]) {
        return -1;
    }
    csilk_json_t* admins = (csilk_json_t*)mf_notification_repo_list_admin_ids(pool);
    if (!admins) {
        return -1;
    }
    size_t n = csilk_json_array_size(admins);
    int    sent = 0;
    for (size_t i = 0; i < n; i++) {
        int64_t uid = db_get_int(csilk_json_array_get(admins, i), "id");
        if (uid <= 0) {
            continue;
        }
        notification_emit_cmd_t item = *cmd;
        item.user_id = uid;
        if (notification_usecase_emit(pool, &item, NULL) >= 0) {
            sent++;
        }
    }
    csilk_json_free(admins);
    return sent > 0 ? 0 : -1;
}

static const char*
json_str_or(const csilk_json_t* row, const char* key, const char* fallback)
{
    const char* s = csilk_json_get_string(row, key);
    return s ? s : fallback;
}

csilk_json_t*
notification_usecase_format_row(const csilk_json_t* row)
{
    if (!row) {
        return NULL;
    }
    csilk_json_t* obj = csilk_json_object();
    if (!obj) {
        return NULL;
    }
    csilk_json_add_int(obj, "id", db_get_int(row, "id"));
    csilk_json_add_int(obj, "user_id", db_get_int(row, "user_id"));
    csilk_json_add_int(obj, "ledger_id", db_get_int(row, "ledger_id"));
    csilk_json_add_string(obj, "ledger_name", json_str_or(row, "ledger_name", ""));
    csilk_json_add_string(obj, "category", json_str_or(row, "category", "system"));
    csilk_json_add_string(obj, "severity", json_str_or(row, "severity", "info"));
    csilk_json_add_string(obj, "title", json_str_or(row, "title", ""));
    csilk_json_add_string(obj, "content", json_str_or(row, "content", ""));
    csilk_json_add_string(obj, "action_url", json_str_or(row, "action_url", ""));
    csilk_json_add_int(obj, "is_read", db_get_int(row, "is_read") != 0 ? 1 : 0);

    const char* read_at = csilk_json_get_string(row, "read_at");
    if (read_at && read_at[0]) {
        csilk_json_add_string(obj, "read_at", read_at);
    } else {
        csilk_json_add_null(obj, "read_at");
    }
    csilk_json_add_string(obj, "created_at", json_str_or(row, "created_at", ""));
    return obj;
}

int
notification_usecase_list(csilk_db_pool_t*          pool,
                          int64_t        user_id,
                          int64_t        ledger_id,
                          const char*    category,
                          bool           unread_only,
                          int64_t        page,
                          int64_t        page_size,
                          csilk_json_t** out_resp)
{
    if (!pool || user_id <= 0 || !out_resp) {
        return -1;
    }
    if (page < 1) {
        page = 1;
    }
    if (page_size < 1) {
        page_size = 20;
    }
    if (page_size > 100) {
        page_size = 100;
    }
    const char* eff_cat =
        (category && category[0] && mf_notification_rule_valid_category(category)) ? category : NULL;

    int64_t       total = 0;
    csilk_json_t* raw_list = (csilk_json_t*)mf_notification_repo_list_paged(
        pool, user_id, ledger_id, eff_cat, unread_only, page, page_size, &total);
    int64_t unread_count = mf_notification_repo_unread_count(pool, user_id, ledger_id);

    csilk_json_t* formatted = csilk_json_array();
    if (raw_list) {
        size_t n = csilk_json_array_size(raw_list);
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* item = notification_usecase_format_row(csilk_json_array_get(raw_list, i));
            if (item) {
                csilk_json_array_append(formatted, item);
            }
        }
        csilk_json_free(raw_list);
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_array(resp, "list", formatted);
    csilk_json_add_int(resp, "total", total);
    csilk_json_add_int(resp, "page", page);
    csilk_json_add_int(resp, "page_size", page_size);
    csilk_json_add_int(resp, "unread_count", unread_count);
    *out_resp = resp;
    return 0;
}

int64_t
notification_usecase_unread_count(csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id)
{
    return mf_notification_repo_unread_count(pool, user_id, ledger_id);
}

int
notification_usecase_mark_read(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    return mf_notification_repo_mark_read(pool, user_id, id);
}

int
notification_usecase_mark_all_read(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, const char* category, int64_t* out_affected)
{
    const char* eff_cat =
        (category && category[0] && mf_notification_rule_valid_category(category)) ? category : NULL;
    return mf_notification_repo_mark_all_read(pool, user_id, ledger_id, eff_cat, out_affected);
}

int
notification_usecase_delete(csilk_db_pool_t* pool, int64_t user_id, int64_t id)
{
    return mf_notification_repo_delete(pool, user_id, id);
}

int
notification_usecase_clear_read(
    csilk_db_pool_t* pool, int64_t user_id, int64_t ledger_id, const char* category, int64_t* out_affected)
{
    const char* eff_cat =
        (category && category[0] && mf_notification_rule_valid_category(category)) ? category : NULL;
    return mf_notification_repo_delete_read(pool, user_id, ledger_id, eff_cat, out_affected);
}

int
notification_usecase_purge_expired(csilk_db_pool_t* pool, int read_days, int unread_days)
{
    return mf_notification_repo_purge_expired(pool, read_days, unread_days);
}
