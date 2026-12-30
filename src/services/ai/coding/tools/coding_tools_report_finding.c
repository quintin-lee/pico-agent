#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/review/coding_review_findings.h"
#include "services/ai/tools/tool_helpers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char*
coding_tool_exec_report_finding(const ai_tool_t* tool,
                                const ai_tool_context_t* ctx,
                                const csilk_json_t* args)
{
    (void)tool;
    (void)ctx;
    coding_review_finding_t f;
    memset(&f, 0, sizeof(f));
    char err_buf[256] = {0};
    if (coding_review_findings_add_json(args, &f, err_buf, sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "report_finding: invalid arguments", 0);
    }
    int total = coding_review_findings_count();
    csilk_json_t* res = csilk_json_object();
    if (!res) {
        coding_review_finding_free(&f);
        return ai_tool_json_error("report_finding: out of memory", 0);
    }
    char message[512];
    snprintf(message,
             sizeof(message),
             "Recorded %s finding (%.2f confidence) at %s:%d-%d - %s (%d total).",
             f.priority,
             f.confidence,
             f.file_path ? f.file_path : "",
             f.line_start,
             f.line_end,
             f.title ? f.title : "",
             total);
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_bool(res, "recorded", true);
    csilk_json_add_int(res, "total", total);
    csilk_json_add_string(res, "priority", f.priority);
    csilk_json_add_string(res, "file_path", f.file_path ? f.file_path : "");
    csilk_json_add_int(res, "line_start", f.line_start);
    csilk_json_add_int(res, "line_end", f.line_end);
    csilk_json_add_number(res, "confidence", f.confidence);
    csilk_json_add_string(res, "title", f.title ? f.title : "");
    csilk_json_add_string(res, "suggested_code", f.suggested_code ? f.suggested_code : "");
    csilk_json_add_string(res, "message", message);
    coding_review_finding_free(&f);
    return ai_tool_json_serialize_free(res);
}
