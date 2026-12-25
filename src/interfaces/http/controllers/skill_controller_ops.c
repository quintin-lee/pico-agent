#include "interfaces/http/controllers/skill_controller.h"
#include "interfaces/http/controllers/skill_controller_priv.h"
#include "application/skill/usecases.h"
#include "application/task/async_task_manager.h"
#include "common/response.h"
#include "common/ctx.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
api_ai_skills_toggle(csilk_ctx_t* c)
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
    int           enabled = 1;
    if (body) {
        enabled = db_get_int(body, "enabled");
        csilk_json_free(body);
    }

    int rc = skill_usecase_toggle(db_get_pool(), user_id, id, enabled);
    if (rc != 0) {
        respond_error(c, 1002, "Status switch failed");
        return;
    }
    respond_ok(c, NULL);
}

typedef struct {
    int64_t skill_id;
    char*   args;
} skill_test_task_arg_t;

static void
skill_test_task_cleanup(void* raw)
{
    skill_test_task_arg_t* arg = (skill_test_task_arg_t*)raw;
    if (!arg) {
        return;
    }
    free(arg->args);
    free(arg);
}

static int
skill_test_task_fn(csilk_db_pool_t*   pool,
                   int64_t task_id,
                   int64_t user_id,
                   void*   arg,
                   char**  out_result_json,
                   char*   err_buf,
                   size_t  err_cap)
{
    skill_test_task_arg_t* targ = (skill_test_task_arg_t*)arg;
    if (!targ || targ->skill_id <= 0) {
        snprintf(err_buf, err_cap, "Invalid parameter");
        return -1;
    }

    mf_async_task_update_progress(pool, task_id, 20, "Executing L3 skill script in sandbox");

    csilk_json_t* res = NULL;
    int           rc = skill_usecase_test_execute(pool, user_id, targ->skill_id, targ->args, &res);
    if (rc != 0 || !res) {
        if (res) {
            csilk_json_free(res);
        }
        snprintf(err_buf, err_cap, "Test execution failed");
        return -1;
    }

    if (out_result_json) {
        *out_result_json = csilk_json_serialize(res, NULL);
    }
    csilk_json_free(res);
    return 0;
}

void
api_ai_skills_test(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    const char* id_str = csilk_ctx_get_param(c, "id");
    int64_t     id = parse_query_int_strict(id_str, 0);
    if (id <= 0) {
        respond_error(c, 1002, "Invalid skill ID");
        return;
    }

    csilk_db_pool_t* pool = db_get_pool();
    csilk_json_t*    skill_obj = NULL;
    if (skill_usecase_get(pool, user_id, id, &skill_obj) != 0 || !skill_obj) {
        if (skill_obj) {
            csilk_json_free(skill_obj);
        }
        respond_error(c, 1002, "Test execution failed");
        return;
    }

    const char* exec_path = csilk_json_get_string(skill_obj, "exec_path");
    bool        is_l3 = (exec_path && exec_path[0] != '\0');
    csilk_json_free(skill_obj);

    csilk_json_t* body = mf_bind_json(c);
    const char*   args = NULL;
    if (body) {
        args = skill_controller_priv_body_get_str(body, "arguments");
    }

    /* L2 instruction-type skills have no external child process, keep a fast synchronous return */
    if (!is_l3) {
        csilk_json_t* res = NULL;
        int           rc = skill_usecase_test_execute(pool, user_id, id, args, &res);
        if (body) {
            csilk_json_free(body);
        }
        if (rc != 0 || !res) {
            respond_error(c, 1002, "Test execution failed");
            return;
        }
        respond_ok(c, res);
        return;
    }

    /* L3 executable script skills go through the async task queue to avoid blocking the HTTP worker */
    skill_test_task_arg_t* targ = calloc(1, sizeof(*targ));
    if (!targ) {
        if (body) {
            csilk_json_free(body);
        }
        respond_error(c, 500, "Out of memory");
        return;
    }
    targ->skill_id = id;
    if (args) {
        targ->args = strdup(args);
    }
    if (body) {
        csilk_json_free(body);
    }

    char dedupe_key[64];
    snprintf(dedupe_key, sizeof(dedupe_key), "skill:test:%lld", (long long)id);

    bool    deduplicated = false;
    int64_t task_id = mf_async_task_submit(pool,
                                           user_id,
                                           "skill_test",
                                           dedupe_key,
                                           "Queued skill script test execution",
                                           skill_test_task_fn,
                                           targ,
                                           skill_test_task_cleanup,
                                           &deduplicated);
    if (task_id <= 0) {
        respond_error(c, 1002, "Failed to submit async skill test task");
        return;
    }

    mf_async_task_respond_submitted(c, task_id, "skill_test", deduplicated, NULL);
}

void
api_ai_skills_import(csilk_ctx_t* c)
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

    const char* content = skill_controller_priv_body_get_str(body, "content");
    if (!content || content[0] == '\0') {
        csilk_json_free(body);
        respond_error(c, 1002, "SKILL.md content must not be empty");
        return;
    }

    int64_t new_id = 0;
    int     rc = skill_usecase_import_markdown(db_get_pool(), user_id, content, &new_id);
    csilk_json_free(body);

    if (rc == 1004) {
        respond_error(c, 1004, "Import failed: skill name already exists");
        return;
    } else if (rc != 0) {
        respond_error(c, 1002, "Import failed: YAML Frontmatter format invalid or required fields missing");
        return;
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_number(resp, "id", (double)new_id);
    respond_ok(c, resp);
}

void
api_ai_skills_export(csilk_ctx_t* c)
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

    char* out_md = NULL;
    int   rc = skill_usecase_export_markdown(db_get_pool(), user_id, id, &out_md);
    if (rc != 0 || !out_md) {
        respond_error(c, 1002, "Export failed, skill not found");
        return;
    }

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "content", out_md);
    free(out_md);
    respond_ok(c, resp);
}

void
api_ai_skills_reset_defaults(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    int rc = skill_usecase_reset_defaults(db_get_pool(), user_id);
    if (rc != 0) {
        respond_error(c, 1002, "Failed to reset preset skills");
        return;
    }
    respond_ok(c, NULL);
}
