#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_artifact.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char*
coding_tool_exec_read_artifact(const ai_tool_t*         tool,
                               const ai_tool_context_t* ctx,
                               const csilk_json_t*      args)
{
    (void)tool;
    if (!ctx) {
        return ai_tool_json_error("missing tool context", 0);
    }
    const char* id = csilk_json_get_string(args, "id");
    if (!id || !id[0]) {
        id = csilk_json_get_string(args, "artifact_id");
    }
    if (!id || !id[0]) {
        return ai_tool_json_error("artifact id is required", 0);
    }
    int64_t off_raw = db_get_int(args, "offset");
    int64_t max_raw = db_get_int(args, "max_bytes");
    if (max_raw <= 0) {
        max_raw = db_get_int(args, "limit");
    }
    size_t offset = off_raw > 0 ? (size_t)off_raw : 0;
    size_t max_bytes = max_raw > 0 ? (size_t)max_raw : 64u * 1024u;
    if (max_bytes > 512u * 1024u) {
        max_bytes = 512u * 1024u;
    }
    char*  content = NULL;
    size_t got = 0;
    size_t total = 0;
    if (coding_artifact_read(ctx->user_id,
                             ctx->session_id,
                             id,
                             offset,
                             max_bytes,
                             &content,
                             &got,
                             &total) != 0) {
        char msg[256];
        snprintf(msg,
                 sizeof(msg),
                 "artifact '%s' is not available in this session (id must be 16 hex chars from a prior tool hint)",
                 id);
        return ai_tool_json_error(msg, 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "artifact_id", id);
    csilk_json_add_number(res, "offset", (double)offset);
    csilk_json_add_number(res, "bytes_read", (double)got);
    csilk_json_add_number(res, "total_bytes", (double)total);
    csilk_json_add_bool(res, "eof", offset + got >= total);
    if (offset + got < total) {
        csilk_json_add_number(res, "next_offset", (double)(offset + got));
    }
    csilk_json_add_string(res, "content", content ? content : "");
    free(content);
    return ai_tool_json_serialize_free(res);
}
