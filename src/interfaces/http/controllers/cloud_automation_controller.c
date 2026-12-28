/**
 * @file cloud_automation_controller.c
 * @brief HTTP handlers for server-side cloud automations.
 *
 * All handlers are user-scoped via the JWT context; definitions and run
 * history never cross user boundaries (the repository enforces user_id).
 */
#include "interfaces/http/controllers/cloud_automation_controller.h"

#include "application/automation/cloud_automation_scheduler.h"
#include "common/ctx.h"
#include "common/db.h"
#include "common/response.h"
#include "common/schedule_cron.h"
#include "infrastructure/repositories/cloud_automation_repo_impl.h"
#include "interfaces/http/controllers/cloud_automation_events_sse.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CLOUD_AUTOMATION_NAME_MAX 120
#define CLOUD_AUTOMATION_PROMPT_MAX 8192
#define CLOUD_AUTOMATION_ID_MAX 64

static int64_t
now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/** Validate and copy the schedule block; returns 0 on success. */
static int
parse_schedule(const csilk_json_t* body,
               char*               kind_out,
               size_t              kind_cap,
               char*               expr_out,
               size_t              expr_cap,
               char*               tz_out,
               size_t              tz_cap,
               const char**        err_out)
{
    const csilk_json_t* sch = csilk_json_get(body, "schedule");
    if (!sch || !csilk_json_is_object(sch)) {
        *err_out = "schedule object is required";
        return -1;
    }
    const char* kind = csilk_json_get_string(sch, "kind");
    const char* expr = csilk_json_get_string(sch, "expr");
    if (!kind || !expr || !kind[0] || !expr[0]) {
        *err_out = "schedule.kind and schedule.expr are required";
        return -1;
    }
    if (strcmp(kind, "interval") != 0 && strcmp(kind, "cron") != 0) {
        *err_out = "schedule.kind must be interval or cron";
        return -1;
    }
    const char* tz = csilk_json_get_string(sch, "tz");
    if (tz && tz[0] && strlen(tz) < 64 && !pico_tz_valid(tz)) {
        *err_out = "unknown schedule timezone";
        return -1;
    }
    if (!pico_schedule_expr_valid(kind, expr, (tz && tz[0]) ? tz : "system", now_ms())) {
        *err_out = "invalid schedule expression";
        return -1;
    }
    snprintf(kind_out, kind_cap, "%s", kind);
    snprintf(expr_out, expr_cap, "%s", expr);
    snprintf(tz_out, tz_cap, "%s", (tz && tz[0]) ? tz : "system");
    return 0;
}

static void
api_cloud_automations_list(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* rows = cloud_automation_repo_list(db_get_pool(), user_id);
    if (!rows) {
        respond_error(c, 500, "Failed to list cloud automations");
        return;
    }
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_array(out, "items", rows);
    respond_ok(c, out);
}

static void
api_cloud_automations_create(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    const char* name = csilk_json_get_string(body, "name");
    const char* prompt = csilk_json_get_string(body, "prompt");
    if (!name || !name[0] || strlen(name) > CLOUD_AUTOMATION_NAME_MAX) {
        csilk_json_free(body);
        respond_bad_request(c, "name is required (max 120 chars)");
        return;
    }
    if (!prompt || !prompt[0] || strlen(prompt) > CLOUD_AUTOMATION_PROMPT_MAX) {
        csilk_json_free(body);
        respond_bad_request(c, "prompt is required (max 8192 chars)");
        return;
    }
    char kind[16] = {0};
    char expr[128] = {0};
    char tz_buf[64] = "system";
    const char* err = NULL;
    if (parse_schedule(body, kind, sizeof(kind), expr, sizeof(expr), tz_buf, sizeof(tz_buf), &err) != 0) {
        csilk_json_free(body);
        respond_bad_request(c, err);
        return;
    }
    const char* model = csilk_json_get_string(body, "model");
    const char* provider = csilk_json_get_string(body, "provider");
    bool enabled = csilk_json_as_bool(csilk_json_get(body, "enabled"), true);

    /* Copy every input out of the JSON body BEFORE freeing it: the repo binds
     * these pointers synchronously, but a use-after-free here corrupts the
     * stored row (observed as mojibake in the name column). */
    char name_buf[CLOUD_AUTOMATION_NAME_MAX + 1];
    char prompt_buf[CLOUD_AUTOMATION_PROMPT_MAX + 1];
    char model_buf[128] = {0};
    char provider_buf[64] = {0};
    snprintf(name_buf, sizeof(name_buf), "%s", name);
    snprintf(prompt_buf, sizeof(prompt_buf), "%s", prompt);
    if (model && model[0]) {
        snprintf(model_buf, sizeof(model_buf), "%s", model);
    }
    if (provider && provider[0]) {
        snprintf(provider_buf, sizeof(provider_buf), "%s", provider);
    }

    char id[64];
    snprintf(id, sizeof(id), "ca_%lld", (long long)now_ms());
    cloud_automation_def_t def = {
        .id = id,
        .user_id = user_id,
        .name = name_buf,
        .prompt = prompt_buf,
        .schedule_kind = kind,
        .schedule_expr = expr,
        .tz = tz_buf,
        .model = model_buf[0] ? model_buf : NULL,
        .provider = provider_buf[0] ? provider_buf : NULL,
        .enabled = enabled,
    };
    int64_t now = now_ms();
    bool ok = false;
    int64_t next = pico_schedule_next_after(kind, expr, tz_buf, now, &ok);
    if (!ok) {
        next = 0;
    }
    csilk_json_free(body);
    if (cloud_automation_repo_upsert(db_get_pool(), &def, next, now) != 0) {
        respond_error(c, 500, "Failed to save cloud automation");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "id", id);
    csilk_json_add_number(res, "next_run_at", (double)next);
    respond_ok(c, res);
}

static void
api_cloud_automations_update(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* id = csilk_ctx_get_param(c, "id");
    if (!id || !id[0] || strlen(id) >= CLOUD_AUTOMATION_ID_MAX) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }
    csilk_json_t* existing = cloud_automation_repo_get(db_get_pool(), user_id, id);
    if (!existing) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        csilk_json_free(existing);
        respond_bad_request(c, "Request body must be JSON");
        return;
    }
    /* Merge semantics: absent fields keep the stored value. */
    const char* name = csilk_json_get_string(body, "name");
    const char* prompt = csilk_json_get_string(body, "prompt");
    char kind[16] = {0};
    char expr[128] = {0};
    char tz_buf[64] = "system";
    snprintf(kind, sizeof(kind), "%s", csilk_json_get_string(existing, "schedule_kind"));
    snprintf(expr, sizeof(expr), "%s", csilk_json_get_string(existing, "schedule_expr"));
    {
        const char* stored_tz = csilk_json_get_string(existing, "tz");
        snprintf(tz_buf, sizeof(tz_buf), "%s", (stored_tz && stored_tz[0]) ? stored_tz : "system");
    }
    const char* err = NULL;
    if (csilk_json_get(body, "schedule") &&
        parse_schedule(body, kind, sizeof(kind), expr, sizeof(expr), tz_buf, sizeof(tz_buf), &err) != 0) {
        csilk_json_free(body);
        csilk_json_free(existing);
        respond_bad_request(c, err);
        return;
    }
    if ((name && (!name[0] || strlen(name) > CLOUD_AUTOMATION_NAME_MAX)) ||
        (prompt && (!prompt[0] || strlen(prompt) > CLOUD_AUTOMATION_PROMPT_MAX))) {
        csilk_json_free(body);
        csilk_json_free(existing);
        respond_bad_request(c, "Invalid name or prompt");
        return;
    }
    /* Snapshot merge inputs into local buffers before freeing the JSON: the
     * repo binds these pointers synchronously, but freed-body pointers would
     * otherwise corrupt the upserted row. */
    char name_buf[CLOUD_AUTOMATION_NAME_MAX + 1] = {0};
    char prompt_buf[CLOUD_AUTOMATION_PROMPT_MAX + 1] = {0};
    char model_buf[128] = {0};
    char provider_buf[64] = {0};
    if (name && name[0]) {
        snprintf(name_buf, sizeof(name_buf), "%s", name);
    } else {
        const char* n = csilk_json_get_string(existing, "name");
        snprintf(name_buf, sizeof(name_buf), "%s", n ? n : "");
    }
    if (prompt && prompt[0]) {
        snprintf(prompt_buf, sizeof(prompt_buf), "%s", prompt);
    } else {
        const char* p = csilk_json_get_string(existing, "prompt");
        snprintf(prompt_buf, sizeof(prompt_buf), "%s", p ? p : "");
    }
    const char* body_model = csilk_json_get_string(body, "model");
    const char* body_provider = csilk_json_get_string(body, "provider");
    if (body_model && body_model[0]) {
        snprintf(model_buf, sizeof(model_buf), "%s", body_model);
    }
    if (body_provider && body_provider[0]) {
        snprintf(provider_buf, sizeof(provider_buf), "%s", body_provider);
    }
    bool enabled = csilk_json_as_bool(csilk_json_get(body, "enabled"),
                                      csilk_json_as_bool(csilk_json_get(existing, "enabled"), true));
    cloud_automation_def_t def = {
        .id = id,
        .user_id = user_id,
        .name = name_buf,
        .prompt = prompt_buf,
        .schedule_kind = kind,
        .schedule_expr = expr,
        .tz = tz_buf,
        .model = model_buf[0] ? model_buf : NULL,
        .provider = provider_buf[0] ? provider_buf : NULL,
        .enabled = enabled,
    };
    int64_t now = now_ms();
    bool ok = false;
    int64_t next = pico_schedule_next_after(kind, expr, tz_buf, now, &ok);
    if (!ok) {
        next = 0;
    }
    csilk_json_free(body);
    csilk_json_free(existing);
    if (cloud_automation_repo_upsert(db_get_pool(), &def, next, now) != 0) {
        respond_error(c, 500, "Failed to update cloud automation");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_number(res, "next_run_at", (double)next);
    respond_ok(c, res);
}

static void
api_cloud_automations_delete(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* id = csilk_ctx_get_param(c, "id");
    if (!id || !id[0]) {
        respond_bad_request(c, "Missing id");
        return;
    }
    if (cloud_automation_repo_delete(db_get_pool(), user_id, id) <= 0) {
        respond_not_found(c);
        return;
    }
    respond_ok_null(c);
}

static void
api_cloud_automations_run(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* id = csilk_ctx_get_param(c, "id");
    if (!id || !id[0]) {
        respond_bad_request(c, "Missing id");
        return;
    }
    if (cloud_automation_scheduler_run_now(db_get_pool(), user_id, id) != 0) {
        respond_not_found(c);
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    respond_ok(c, res);
}

static void
api_cloud_automations_runs(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }
    const char* id = csilk_ctx_get_param(c, "id");
    if (!id || !id[0]) {
        respond_bad_request(c, "Missing id");
        return;
    }
    int64_t limit = 20;
    const char* lim = csilk_ctx_get_query(c, "limit");
    if (lim && lim[0]) {
        long long v = strtoll(lim, NULL, 10);
        if (v > 0) {
            limit = v > 200 ? 200 : v;
        }
    }
    csilk_json_t* rows = cloud_automation_run_repo_list(db_get_pool(), user_id, id, (int)limit);
    if (!rows) {
        respond_error(c, 500, "Failed to list runs");
        return;
    }
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_array(out, "items", rows);
    respond_ok(c, out);
}

void
register_cloud_automation_routes(csilk_app_t* app)
{
    if (!app) {
        return;
    }
    csilk_app_get_ext(app,
                      "/api/ai/automations",
                      api_cloud_automations_list,
                      NULL,
                      NULL,
                      "List cloud automations",
                      "Lists server-side automation definitions for the current user");
    csilk_app_post_ext(app,
                       "/api/ai/automations",
                       api_cloud_automations_create,
                       NULL,
                       NULL,
                       "Create cloud automation",
                       "Creates a server-side scheduled automation");
    csilk_app_put_ext(app,
                      "/api/ai/automations/:id",
                      api_cloud_automations_update,
                      NULL,
                      NULL,
                      "Update cloud automation",
                      "Merge-updates name/prompt/schedule/enabled of one automation");
    csilk_app_delete_ext(app,
                         "/api/ai/automations/:id",
                         api_cloud_automations_delete,
                         NULL,
                         NULL,
                         "Delete cloud automation",
                         "Removes one automation definition");
    csilk_app_post_ext(app,
                       "/api/ai/automations/:id/run",
                       api_cloud_automations_run,
                       NULL,
                       NULL,
                       "Run cloud automation now",
                       "Triggers an immediate manual run");
    csilk_app_get_ext(app,
                      "/api/ai/automations/:id/runs",
                      api_cloud_automations_runs,
                      NULL,
                      NULL,
                      "List cloud automation runs",
                      "Paged run history for one automation");
    csilk_app_get_ext(app,
                      "/api/ai/automations/events",
                      api_cloud_automations_events_sse,
                      NULL,
                      NULL,
                      "Cloud automation events (SSE)",
                      "Streams run lifecycle events for the current user");
}