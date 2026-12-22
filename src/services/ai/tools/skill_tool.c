#include "services/ai/coding/coding_skills.h"
#include "services/ai/tools/skill_tool.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/tool_helpers.h"
#include "services/ai/tools/tool_spec.h"
#include "services/ai/policy/confirmation.h"
#include "infrastructure/repositories/skill_repo_impl.h"
#include "application/auth/usecases.h"
#include "application/skill/usecases.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char*
exec_use_skill(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    if (!ctx || ctx->user_id <= 0) {
        return strdup("{\"error\":\"invalid context\"}");
    }

    const char* skill_name = args ? csilk_json_get_string(args, "skill_name") : NULL;
    if (!skill_name || !skill_name[0]) {
        return strdup("{\"error\":\"skill_name is required\"}");
    }

    if (!ctx->pool && ctx->workspace_root[0]) {
        coding_skill_meta_t meta;
        memset(&meta, 0, sizeof(meta));
        char* content = coding_skills_read_content(ctx->workspace_root, skill_name, &meta);
        if (!content) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Skill '%s' not found", skill_name);
            return ai_tool_json_error(msg, 0);
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_bool(res, "ok", true);
        csilk_json_add_string(res, "name", meta.name);
        csilk_json_add_string(res, "source", meta.source);
        csilk_json_add_string(res, "path", meta.path);
        csilk_json_add_string(res, "instructions", content);
        free(content);
        return ai_tool_json_serialize_free(res);
    }

    if (!ctx->pool) {
        return strdup("{\"error\":\"invalid context\"}");
    }

    const char* skill_args = args ? csilk_json_get_string(args, "arguments") : NULL;

    csilk_json_t* sk =
        skill_repo_get_by_name((csilk_db_pool_t*)ctx->pool, ctx->user_id, skill_name);
    if (!sk) {
        csilk_json_t* err_obj = csilk_json_object();
        char          msg[128];
        snprintf(msg, sizeof(msg), "Skill '%s' not found", skill_name);
        csilk_json_add_string(err_obj, "error", msg);
        size_t len = 0;
        char*  out = csilk_json_serialize(err_obj, &len);
        csilk_json_free(err_obj);
        return out;
    }

    int enabled = db_get_int(sk, "enabled");
    if (enabled == 0) {
        csilk_json_free(sk);
        csilk_json_t* err_obj = csilk_json_object();
        char          msg[128];
        snprintf(msg, sizeof(msg), "Skill '%s' is disabled", skill_name);
        csilk_json_add_string(err_obj, "error", msg);
        size_t len = 0;
        char*  out = csilk_json_serialize(err_obj, &len);
        csilk_json_free(err_obj);
        return out;
    }

    int64_t     id = (int64_t)db_get_num(sk, "id");
    const char* exec_path = csilk_json_get_string(sk, "exec_path");
    const char* exec_root = csilk_json_get_string(sk, "exec_root");
    const char* resolved_name = csilk_json_get_string(sk, "name");

    if (exec_path && exec_path[0] != '\0') {
        if (!auth_usecase_is_instance_admin(ctx->pool, ctx->user_id)) {
            csilk_json_free(sk);
            return ai_tool_json_error("Forbidden: L3 技能脚本执行仅限管理员", 1004);
        }

        const char*   sname = (resolved_name && resolved_name[0]) ? resolved_name : skill_name;
        const char*   sargs = (skill_args && skill_args[0]) ? skill_args : "";
        csilk_json_t* proposed_args = csilk_json_object();
        csilk_json_add_number(proposed_args, "skill_id", (double)id);
        csilk_json_add_string(proposed_args, "skill_name", sname);
        csilk_json_add_string(proposed_args, "exec_path", exec_path);
        csilk_json_add_string(proposed_args, "exec_root", exec_root ? exec_root : "");
        csilk_json_add_string(proposed_args, "arguments", sargs);

        char summary[256];
        snprintf(summary,
                 sizeof(summary),
                 "L3 技能 #%lld · %s (%s)",
                 (long long)id,
                 sname,
                 exec_path);

        csilk_json_t* details = csilk_json_array();
        ai_tool_detail_add(details, "技能名称", sname, false);
        ai_tool_detail_add(details, "脚本路径", exec_path, false);
        ai_tool_detail_add(
            details, "工作根目录", (exec_root && exec_root[0]) ? exec_root : "—", false);
        ai_tool_detail_add(details, "运行参数", sargs[0] ? sargs : "（无）", false);

        csilk_json_t* extra = csilk_json_object();
        csilk_json_add_string(extra, "operation", "execute");
        csilk_json_add_string(extra, "exec_path", exec_path);
        csilk_json_add_string(extra, "exec_root", exec_root ? exec_root : "");
        csilk_json_add_string(extra, "target_summary", summary);
        csilk_json_add_array(extra, "target_details", details);
        csilk_json_add_string(
            extra, "danger_warning", "即将以受限沙箱模式执行本地 L3 技能脚本，请核对参数安全");
        csilk_json_add_bool(extra, "requires_confirmation", true);

        csilk_json_free(sk);

        char* out = ai_tool_propose_finalize(
            ctx, "execute_l3_skill", "confirm_l3_skill", AI_RISK_CRITICAL, proposed_args, extra);
        csilk_json_free(proposed_args);
        csilk_json_free(extra);
        return out;
    }

    csilk_json_free(sk);

    csilk_json_t* res = NULL;
    int           rc = skill_usecase_test_execute(ctx->pool, ctx->user_id, id, skill_args, &res);
    if (rc != 0 || !res) {
        return strdup("{\"error\":\"Failed to execute skill\"}");
    }

    size_t len = 0;
    char*  s = csilk_json_serialize(res, &len);
    csilk_json_free(res);
    return s;
}

static char*
exec_confirm_l3_skill(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    char* verr = ai_tool_confirm_verify(ctx, "confirm_l3_skill", args);
    if (verr) {
        return verr;
    }

    if (!auth_usecase_is_instance_admin(ctx->pool, ctx->user_id)) {
        return ai_tool_json_error("Forbidden: L3 技能脚本执行仅限管理员", 1004);
    }

    int64_t     skill_id = args ? (int64_t)db_get_num(args, "skill_id") : 0;
    const char* skill_args = args ? csilk_json_get_string(args, "arguments") : NULL;
    const char* prop_exec_path = args ? csilk_json_get_string(args, "exec_path") : NULL;
    const char* prop_exec_root = args ? csilk_json_get_string(args, "exec_root") : NULL;
    if (skill_id <= 0) {
        return ai_tool_json_error("invalid skill_id", 1002);
    }

    csilk_json_t* sk_chk = skill_repo_get((csilk_db_pool_t*)ctx->pool, ctx->user_id, skill_id);
    if (!sk_chk || db_get_int(sk_chk, "enabled") == 0) {
        if (sk_chk) {
            csilk_json_free(sk_chk);
        }
        return ai_tool_json_error("Forbidden: 目标 L3 技能不存在或已禁用", 1004);
    }
    const char* cur_ep = csilk_json_get_string(sk_chk, "exec_path");
    const char* cur_er = csilk_json_get_string(sk_chk, "exec_root");
    bool        ep_mismatch =
        prop_exec_path && strcmp(prop_exec_path, cur_ep ? cur_ep : "") != 0;
    bool er_mismatch =
        prop_exec_root && strcmp(prop_exec_root, cur_er ? cur_er : "") != 0;
    csilk_json_free(sk_chk);
    if (ep_mismatch || er_mismatch) {
        return ai_tool_json_error("Forbidden: 技能脚本配置已在确认前变更，请重新发起执行请求", 1004);
    }

    csilk_json_t* res = NULL;
    int           rc = skill_usecase_test_execute(
        ctx->pool, ctx->user_id, skill_id, (skill_args && skill_args[0]) ? skill_args : NULL, &res);
    if (rc == 1004) {
        return ai_tool_json_error("Forbidden: L3 技能脚本执行仅限管理员", 1004);
    }
    if (rc != 0 || !res) {
        return ai_tool_json_error("Failed to execute L3 skill", rc > 0 ? rc : 500);
    }

    const char* st = csilk_json_get_string(res, "status");
    csilk_json_add_bool(res, "success", (st && strcmp(st, "success") == 0));
    return ai_tool_json_serialize_free(res);
}

static char*
exec_list_skills(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    (void)args;
    if (!ctx || ctx->user_id <= 0) {
        return strdup("{\"error\":\"invalid context\"}");
    }
    if (!ctx->pool && ctx->workspace_root[0]) {
        coding_skill_meta_t items[64];
        size_t              cnt = coding_skills_discover(ctx->workspace_root, items, 64);
        csilk_json_t*       arr = csilk_json_array();
        for (size_t i = 0; i < cnt; i++) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "name", items[i].name);
            csilk_json_add_string(o, "description", items[i].description);
            csilk_json_add_string(o, "source", items[i].source);
            csilk_json_add_string(o, "path", items[i].path);
            csilk_json_array_append(arr, o);
        }
        csilk_json_t* res = csilk_json_object();
        csilk_json_add_array(res, "skills", arr);
        return ai_tool_json_serialize_free(res);
    }
    if (!ctx->pool) {
        return strdup("{\"error\":\"invalid context\"}");
    }

    csilk_json_t* list = NULL;
    int           rc = skill_usecase_list(ctx->pool, ctx->user_id, NULL, 1, &list);
    if (rc != 0 || !list) {
        return strdup("{\"skills\":[]}");
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_array(res, "skills", list);
    size_t len = 0;
    char*  s = csilk_json_serialize(res, &len);
    csilk_json_free(res);
    return s;
}

static const ai_tool_spec_t s_skill_tool_specs[] = {
    {
        .name = "use_skill",
        .description =
            "加载并调用已启用的领域专属技能（Agent Skill）：L2 技能直接返回规则指令；L3 脚本技能需生成高危确认卡片由管理员确认后在沙箱执行",
        .permission = AI_PERM_READ,
        .risk = AI_RISK_LOW,
        .execute = exec_use_skill,
        .param_count = 2,
        .params = {
            AI_TOOL_PARAM_REQ("skill_name",
                              "string",
                              "要调用的技能名称（kebab-case，如 financial-health-auditor）"),
            AI_TOOL_PARAM("arguments", "string", "传递给技能的可选参数或上下文 JSON 字符串"),
        },
    },
    {
        .name = "confirm_l3_skill",
        .description = "确认并在沙箱内执行管理员 L3 技能脚本（校验确认令牌与管理员权限）",
        .action_type = "execute_l3_skill",
        .permission = AI_PERM_SENSITIVE,
        .risk = AI_RISK_CRITICAL,
        .is_mutation = true,
        .requires_id = true,
        .internal_only = true,
        .execute = exec_confirm_l3_skill,
        .param_count = 6,
        .params = {
            AI_TOOL_PARAM_REQ("skill_id", "integer", "技能 ID"),
            AI_TOOL_PARAM("skill_name", "string", "技能名称"),
            AI_TOOL_PARAM("exec_path", "string", "绑定脚本路径"),
            AI_TOOL_PARAM("exec_root", "string", "绑定工作根目录"),
            AI_TOOL_PARAM("arguments", "string", "脚本参数"),
            AI_TOOL_PARAM_REQ("draft_token", "string", "防伪确认令牌"),
        },
    },
    {
        .name = "list_skills",
        .description = "列出当前用户已启用的所有 AI 专属技能及其描述和分类",
        .permission = AI_PERM_READ,
        .risk = AI_RISK_LOW,
        .execute = exec_list_skills,
    },
};

void
ai_tool_skill_register_all(void)
{
    ai_tool_register_specs(s_skill_tool_specs,
                           sizeof(s_skill_tool_specs) / sizeof(s_skill_tool_specs[0]));
}
