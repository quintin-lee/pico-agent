#include "services/ai/tools/report_tool.h"
#include "services/ai/tools/tool_spec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

static char*
exec_get_current_time(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    (void)args;
    time_t    now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);

    char dt[64], d[32], t_str[32];
    snprintf(dt,
             sizeof(dt),
             "%04d-%02d-%02d %02d:%02d:%02d",
             tm_buf.tm_year + 1900,
             tm_buf.tm_mon + 1,
             tm_buf.tm_mday,
             tm_buf.tm_hour,
             tm_buf.tm_min,
             tm_buf.tm_sec);
    snprintf(
        d, sizeof(d), "%04d-%02d-%02d", tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday);
    snprintf(t_str, sizeof(t_str), "%02d:%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "datetime", dt);
    csilk_json_add_string(res, "date", d);
    csilk_json_add_string(res, "time", t_str);
    csilk_json_add_number(res, "timestamp", (double)now);
    csilk_json_add_string(
        res, "timezone", ctx && ctx->timezone[0] ? ctx->timezone : "Asia/Shanghai");

    size_t len = 0;
    char*  s = csilk_json_serialize(res, &len);
    csilk_json_free(res);
    return s;
}

static char*
exec_calculate_date_range(const ai_tool_t*         tool,
                          const ai_tool_context_t* ctx,
                          const csilk_json_t*      args)
{
    (void)tool;
    (void)ctx;
    const char* range_type = args ? csilk_json_get_string(args, "range_type") : "this_month";
    if (!range_type || !range_type[0]) {
        range_type = "this_month";
    }

    time_t    now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);

    char start_date[32] = {0}, end_date[32] = {0};

    if (strcmp(range_type, "today") == 0) {
        snprintf(start_date,
                 sizeof(start_date),
                 "%04d-%02d-%02d",
                 tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1,
                 tm_buf.tm_mday);
        snprintf(end_date, sizeof(end_date), "%s", start_date);
    } else if (strcmp(range_type, "this_month") == 0) {
        snprintf(start_date,
                 sizeof(start_date),
                 "%04d-%02d-01",
                 tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1);
        snprintf(end_date,
                 sizeof(end_date),
                 "%04d-%02d-%02d",
                 tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1,
                 tm_buf.tm_mday);
    } else if (strcmp(range_type, "last_month") == 0) {
        tm_buf.tm_mday = 1;
        tm_buf.tm_isdst = -1;
        tm_buf.tm_mon -= 1;
        mktime(&tm_buf);
        int              y = tm_buf.tm_year + 1900;
        int              m = tm_buf.tm_mon + 1;
        static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        int              last_day = (m >= 1 && m <= 12) ? mdays[m - 1] : 30;
        if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) {
            last_day = 29;
        }
        snprintf(start_date, sizeof(start_date), "%04d-%02d-01", y, m);
        snprintf(end_date, sizeof(end_date), "%04d-%02d-%02d", y, m, last_day);
    } else if (strcmp(range_type, "last_year") == 0) {
        int last_y = tm_buf.tm_year + 1900 - 1;
        snprintf(start_date, sizeof(start_date), "%04d-01-01", last_y);
        snprintf(end_date, sizeof(end_date), "%04d-12-31", last_y);
    } else if (strcmp(range_type, "this_year") == 0) {
        snprintf(start_date, sizeof(start_date), "%04d-01-01", tm_buf.tm_year + 1900);
        snprintf(end_date,
                 sizeof(end_date),
                 "%04d-%02d-%02d",
                 tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1,
                 tm_buf.tm_mday);
    } else {
        snprintf(start_date,
                 sizeof(start_date),
                 "%04d-%02d-01",
                 tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1);
        snprintf(end_date,
                 sizeof(end_date),
                 "%04d-%02d-%02d",
                 tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1,
                 tm_buf.tm_mday);
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "range_type", range_type);
    csilk_json_add_string(res, "start_date", start_date);
    csilk_json_add_string(res, "end_date", end_date);

    size_t len = 0;
    char*  s = csilk_json_serialize(res, &len);
    csilk_json_free(res);
    return s;
}

char*
ai_tool_parse_file_to_string(
    csilk_db_pool_t* pool, const char* data, size_t data_len, const char* filename, size_t max_len)
{
    (void)pool;
    (void)filename;
    if (!data || data_len == 0) {
        return NULL;
    }
    size_t copy_len = data_len < max_len ? data_len : max_len;
    char*  out = (char*)malloc(copy_len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, data, copy_len);
    out[copy_len] = '\0';
    return out;
}

static const ai_tool_spec_t s_report_tool_specs[] = {
    {
        .name = "get_current_time",
        .description = "Get the current server's standard time, date and timezone information",
        .permission = AI_PERM_READ,
        .risk = AI_RISK_LOW,
        .execute = exec_get_current_time,
    },
    {
        .name = "calculate_date_range",
        .description = "Compute a start/end date range from natural-language semantics (YYYY-MM-DD)",
        .permission = AI_PERM_READ,
        .risk = AI_RISK_LOW,
        .execute = exec_calculate_date_range,
        .param_count = 1,
        .params = {
            AI_TOOL_PARAM_REQ("range_type",
                              "string",
                              "Time span: today, this_month, last_month, this_year, last_year"),
        },
    },
};

void
ai_tool_report_register_all(void)
{
    ai_tool_register_specs(s_report_tool_specs,
                           sizeof(s_report_tool_specs) / sizeof(s_report_tool_specs[0]));
}
