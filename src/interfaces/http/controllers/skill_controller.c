#include "interfaces/http/controllers/skill_controller.h"
#include "interfaces/http/controllers/skill_controller_priv.h"
#include "application/skill/usecases.h"
#include "application/skill/dtos.h"
#include "application/auth/usecases.h"
#include "common/response.h"
#include "common/ctx.h"
#include "common/db.h"
#include <string.h>

void
api_ai_skills_list(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* category = csilk_ctx_get_query(c, "category");
    const char* en_str = csilk_ctx_get_query(c, "enabled_only");
    int         enabled_only = (en_str && strcmp(en_str, "1") == 0) ? 1 : 0;

    int64_t page = 1;
    int64_t page_size = 20;
    parse_page_params(c, &page, &page_size);

    csilk_json_t* data = NULL;
    int64_t       total = 0;
    int           rc = skill_usecase_list_paged(
        db_get_pool(), user_id, category, enabled_only, page, page_size, &data, &total);

    /* Lazy seed of preset skills: when the user specifies no filter and the total is 0, automatically seed default skills */
    if (rc == 0 && total == 0 && (!category || !category[0]) && !enabled_only) {
        if (data) {
            csilk_json_free(data);
            data = NULL;
        }
        skill_usecase_seed_defaults(db_get_pool(), user_id);
        rc = skill_usecase_list_paged(
            db_get_pool(), user_id, category, enabled_only, page, page_size, &data, &total);
    }

    if (rc != 0 || !data) {
        if (data) {
            csilk_json_free(data);
        }
        respond_error(c, 500, "Failed to query skill list");
        return;
    }
    respond_page_ok(c, data, total, page, page_size);
}

void
api_ai_skills_get(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, 0);
    if (id <= 0) {
        respond_error(c, 1002, "Invalid skill ID");
        return;
    }

    csilk_json_t* data = NULL;
    int           rc = skill_usecase_get(db_get_pool(), user_id, id, &data);
    if (rc != 0 || !data) {
        respond_error(c, 1002, "Skill not found");
        return;
    }
    respond_ok(c, data);
}

void
api_ai_skills_create(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_error(c, 1002, "Request body must be valid JSON");
        return;
    }

    const char* name = skill_controller_priv_body_get_str(body, "name");
    const char* desc = skill_controller_priv_body_get_str(body, "description");
    if (!name || !desc) {
        csilk_json_free(body);
        respond_error(c, 1002, "Skill name and description are required");
        return;
    }

    mf_skill_create_dto_t dto = {0};
    strncpy(dto.name, name, sizeof(dto.name) - 1);
    strncpy(dto.description, desc, sizeof(dto.description) - 1);

    const char* lic = skill_controller_priv_body_get_str(body, "license");
    if (lic) {
        strncpy(dto.license, lic, sizeof(dto.license) - 1);
    }

    const char* comp = skill_controller_priv_body_get_str(body, "compatibility");
    if (comp) {
        strncpy(dto.compatibility, comp, sizeof(dto.compatibility) - 1);
    }

    const char* cat = skill_controller_priv_body_get_str(body, "category");
    strncpy(dto.category, (cat && cat[0]) ? cat : "general", sizeof(dto.category) - 1);

    const char* tags = skill_controller_priv_body_get_str(body, "tags");
    if (tags) {
        strncpy(dto.tags, tags, sizeof(dto.tags) - 1);
    }

    dto.enabled = db_get_bool(body, "enabled") ? 1 : 0;
    if (csilk_json_get(body, "enabled") == NULL) {
        dto.enabled = 1;
    }

    const char* l2 = skill_controller_priv_body_get_str(body, "instructions_l2");
    dto.instructions_l2 = l2 ? l2 : "";

    const char* bk = skill_controller_priv_body_get_str(body, "backend");
    dto.backend =
        (bk && strcmp(bk, "remote") == 0) ? MF_SKILL_BACKEND_REMOTE : MF_SKILL_BACKEND_LOCAL;

    const char* root = skill_controller_priv_body_get_str(body, "exec_root");
    if (root) {
        strncpy(dto.exec_cfg.root, root, sizeof(dto.exec_cfg.root) - 1);
    }

    const char* path = skill_controller_priv_body_get_str(body, "exec_path");
    if (path) {
        strncpy(dto.exec_cfg.path, path, sizeof(dto.exec_cfg.path) - 1);
    }

    const char* args = skill_controller_priv_body_get_str(body, "exec_args");
    if (args) {
        strncpy(dto.exec_cfg.args, args, sizeof(dto.exec_cfg.args) - 1);
    }

    const char* env = skill_controller_priv_body_get_str(body, "exec_env");
    if (env) {
        strncpy(dto.exec_cfg.env, env, sizeof(dto.exec_cfg.env) - 1);
    }

    dto.exec_cfg.timeout_ms = db_get_int(body, "timeout_ms");
    dto.exec_cfg.max_output_bytes = db_get_int(body, "max_output_bytes");

    // Security gate: L3 process execution requires admin
    if (dto.exec_cfg.path[0] != '\0') {
        if (!auth_usecase_is_instance_admin(db_get_pool(), user_id)) {
            csilk_json_free(body);
            respond_forbidden(c, "Only the instance administrator may configure local script process execution");
            return;
        }
    }

    int64_t new_id = 0;
    int     rc = skill_usecase_create(db_get_pool(), user_id, &dto, &new_id);
    csilk_json_free(body);
    if (rc == 1004) {
        respond_error(c, 1004, "Skill name already exists");
        return;
    } else if (rc != 0) {
        respond_error(c, 1002, "Validation failed; check the name format (kebab-case) and path");
        return;
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_number(resp, "id", (double)new_id);
    respond_ok(c, resp);
}

void
api_ai_skills_update(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, 0);
    if (id <= 0) {
        respond_error(c, 1002, "Invalid skill ID");
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_error(c, 1002, "Request body must be valid JSON");
        return;
    }

    const char* desc = skill_controller_priv_body_get_str(body, "description");
    if (!desc) {
        csilk_json_free(body);
        respond_error(c, 1002, "Skill description must not be empty");
        return;
    }

    mf_skill_update_dto_t dto = {0};
    strncpy(dto.description, desc, sizeof(dto.description) - 1);

    const char* lic = skill_controller_priv_body_get_str(body, "license");
    if (lic) {
        strncpy(dto.license, lic, sizeof(dto.license) - 1);
    }

    const char* comp = skill_controller_priv_body_get_str(body, "compatibility");
    if (comp) {
        strncpy(dto.compatibility, comp, sizeof(dto.compatibility) - 1);
    }

    const char* cat = skill_controller_priv_body_get_str(body, "category");
    strncpy(dto.category, (cat && cat[0]) ? cat : "general", sizeof(dto.category) - 1);

    const char* tags = skill_controller_priv_body_get_str(body, "tags");
    if (tags) {
        strncpy(dto.tags, tags, sizeof(dto.tags) - 1);
    }

    if (csilk_json_get(body, "enabled")) {
        dto.has_enabled = 1;
        dto.enabled = db_get_bool(body, "enabled") ? 1 : 0;
    }

    const char* l2 = skill_controller_priv_body_get_str(body, "instructions_l2");
    dto.instructions_l2 = l2 ? l2 : "";

    const char* bk = skill_controller_priv_body_get_str(body, "backend");
    dto.backend =
        (bk && strcmp(bk, "remote") == 0) ? MF_SKILL_BACKEND_REMOTE : MF_SKILL_BACKEND_LOCAL;

    const char* root = skill_controller_priv_body_get_str(body, "exec_root");
    if (root) {
        strncpy(dto.exec_cfg.root, root, sizeof(dto.exec_cfg.root) - 1);
    }

    const char* path = skill_controller_priv_body_get_str(body, "exec_path");
    if (path) {
        strncpy(dto.exec_cfg.path, path, sizeof(dto.exec_cfg.path) - 1);
    }

    const char* args = skill_controller_priv_body_get_str(body, "exec_args");
    if (args) {
        strncpy(dto.exec_cfg.args, args, sizeof(dto.exec_cfg.args) - 1);
    }

    const char* env = skill_controller_priv_body_get_str(body, "exec_env");
    if (env) {
        strncpy(dto.exec_cfg.env, env, sizeof(dto.exec_cfg.env) - 1);
    }

    dto.exec_cfg.timeout_ms = db_get_int(body, "timeout_ms");
    dto.exec_cfg.max_output_bytes = db_get_int(body, "max_output_bytes");

    if (dto.exec_cfg.path[0] != '\0') {
        if (!auth_usecase_is_instance_admin(db_get_pool(), user_id)) {
            csilk_json_free(body);
            respond_forbidden(c, "Only the instance administrator may configure local script process execution");
            return;
        }
    }

    int rc = skill_usecase_update(db_get_pool(), user_id, id, &dto);
    csilk_json_free(body);
    if (rc != 0) {
        respond_error(c, 1002, "Update failed; skill not found or invalid parameters");
        return;
    }
    respond_ok(c, NULL);
}

void
api_ai_skills_delete(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, 0);
    if (id <= 0) {
        respond_error(c, 1002, "Invalid skill ID");
        return;
    }

    int rc = skill_usecase_delete(db_get_pool(), user_id, id);
    if (rc != 0) {
        respond_error(c, 1002, "Delete failed");
        return;
    }
    respond_ok(c, NULL);
}

void
register_skill_routes(csilk_app_t* app)
{
    if (!app) {
        return;
    }
    csilk_app_get(app, "/api/ai/skills", api_ai_skills_list);
    csilk_app_get(app, "/api/ai/skills/:id", api_ai_skills_get);
    csilk_app_post(app, "/api/ai/skills", api_ai_skills_create);
    csilk_app_put(app, "/api/ai/skills/:id", api_ai_skills_update);
    csilk_app_delete(app, "/api/ai/skills/:id", api_ai_skills_delete);
    csilk_app_post(app, "/api/ai/skills/:id/toggle", api_ai_skills_toggle);
    csilk_app_post(app, "/api/ai/skills/:id/test", api_ai_skills_test);
    csilk_app_post(app, "/api/ai/skills/import", api_ai_skills_import);
    csilk_app_get(app, "/api/ai/skills/:id/export", api_ai_skills_export);
    csilk_app_post(app, "/api/ai/skills/reset-defaults", api_ai_skills_reset_defaults);
}
