#pragma once

static int
require_instance_admin(csilk_ctx_t* c, int64_t user_id)
{
    if (auth_usecase_is_instance_admin(db_get_pool(), user_id)) {
        return 1;
    }
    respond_forbidden(c, "仅实例管理员允许管理本地脚本与 Stdio MCP 扩展");
    return 0;
}

/* 安全门禁：非空 secret_ref 仅实例管理员可配置（1004），且必须符合 MCP_SECRET_[A-Za-z0-9_]+ 白名单（1002） */
static int
validate_secret_ref_access(csilk_ctx_t* c, int64_t user_id, const char* secret_ref)
{
    if (!secret_ref || !secret_ref[0]) {
        return 1;
    }
    if (!auth_usecase_is_instance_admin(db_get_pool(), user_id)) {
        respond_error(c, 1004, "仅实例管理员允许配置 secret_ref");
        return 0;
    }
    if (!mf_mcp_secret_ref_valid(secret_ref)) {
        respond_bad_request(c, "secret_ref 非法：仅允许 MCP_SECRET_[A-Za-z0-9_]+");
        return 0;
    }
    return 1;
}

/* Helper: 从请求体 JSON 读取可选字符串字段（缺失返回 NULL） */
static const char*
body_get_str(const csilk_json_t* body, const char* key)
{
    const csilk_json_t* v = csilk_json_get(body, key);
    if (v && csilk_json_is_string(v)) {
        return csilk_json_string_value(v);
    }
    return NULL;
}

/* 创建 MCP 服务器 */
void
api_ai_mcp_servers_create(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "请求体必须为 JSON");
        return;
    }

    const char* transport = body_get_str(body, "transport");
    if (transport && strcmp(transport, "stdio") == 0) {
        if (!require_instance_admin(c, user_id)) {
            csilk_json_free(body);
            return;
        }
    }

    const char* secret_ref = body_get_str(body, "secret_ref");
    if (!validate_secret_ref_access(c, user_id, secret_ref)) {
        csilk_json_free(body);
        return;
    }

    /* 读取 timeout_ms，缺省 30000 */
    int timeout_ms = (int)db_get_num(body, "timeout_ms");
    if (timeout_ms <= 0) {
        timeout_ms = 30000;
    }
    bool has_enabled = (csilk_json_get(body, "enabled") != NULL);

    mf_mcp_create_cmd_t cmd = {
        .user_id = user_id,
        .name = body_get_str(body, "name"),
        .transport = body_get_str(body, "transport"),
        .url = body_get_str(body, "url"),
        .command = body_get_str(body, "command"),
        .args_json = body_get_str(body, "args"),
        .env_json = body_get_str(body, "env"),
        .headers_json = body_get_str(body, "headers"),
        .secret_ref = secret_ref,
        .timeout_ms = timeout_ms,
        .has_enabled = has_enabled,
        .enabled = has_enabled ? (db_get_bool(body, "enabled") != 0) : true,
    };

    int64_t                 new_id = 0;
    mf_mcp_usecase_result_t res = {0};
    int                     rc = mf_mcp_usecase_create(db_get_pool(), &cmd, &new_id, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        csilk_json_t* resp = csilk_json_object();
        csilk_json_add_number(resp, "id", (double)new_id);
        respond_ok(c, resp);
    } else {
        respond_error(
            c, res.code ? res.code : 500, res.message[0] ? res.message : "创建 MCP 服务器失败");
    }
}

/* 更新 MCP 服务器 */
