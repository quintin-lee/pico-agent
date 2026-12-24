#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <limits.h>
#include <string.h>

static bool
is_valid_lsp_action(const char* action)
{
    if (!action || !action[0]) return false;
    static const char* const k_actions[] = {
        "definition", "declaration", "implementation", "references",
        "hover", "symbols", "diagnostics", "call_hierarchy", NULL
    };
    for (int i = 0; k_actions[i]; i++) {
        if (strcmp(action, k_actions[i]) == 0) return true;
    }
    return false;
}

char*
coding_tool_exec_lsp_query(const ai_tool_t* tool, const ai_tool_context_t* ctx, const csilk_json_t* args)
{
    (void)tool;
    const char* action = csilk_json_get_string(args, "action");
    if (!is_valid_lsp_action(action)) {
        return ai_tool_json_error(
            "action must be one of: definition, declaration, implementation, references, hover, symbols, diagnostics, call_hierarchy",
            0);
    }

    const char* path = csilk_json_get_string(args, "path");
    const char* language = csilk_json_get_string(args, "language");
    int         line = (int)db_get_int(args, "line");
    int         column = (int)db_get_int(args, "column");
    const char* symbol = csilk_json_get_string(args, "symbol");
    const char* query = csilk_json_get_string(args, "query");
    const char* direction = csilk_json_get_string(args, "direction");
    int         max_results = (int)db_get_int(args, "max_results");
    int         offset = (int)db_get_int(args, "offset");

    bool need_pos = (strcmp(action, "definition") == 0 ||
                     strcmp(action, "declaration") == 0 ||
                     strcmp(action, "implementation") == 0 ||
                     strcmp(action, "references") == 0 ||
                     strcmp(action, "hover") == 0 ||
                     strcmp(action, "call_hierarchy") == 0);
    if (need_pos && (!path || !path[0] || line < 1)) {
        return ai_tool_json_error("path and 1-based line are required for this lsp_query action", 0);
    }
    if (strcmp(action, "symbols") == 0 && (!path || !path[0]) && (!language || !language[0])) {
        return ai_tool_json_error("path (documentSymbol) or language (workspace/symbol) is required", 0);
    }
    if (strcmp(action, "diagnostics") == 0 && (!path || !path[0]) && (!language || !language[0])) {
        return ai_tool_json_error("path or language is required for diagnostics", 0);
    }
    if (direction && direction[0] &&
        strcmp(direction, "incoming") != 0 && strcmp(direction, "outgoing") != 0) {
        return ai_tool_json_error("direction must be 'incoming' or 'outgoing'", 0);
    }

    char resolved[PATH_MAX] = {0};
    if (path && path[0]) {
        bool allow_outside = (ctx->sandbox_mode == AI_SANDBOX_DANGER_FULL_ACCESS);
        char err_buf[256] = {0};
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   path,
                                   false,
                                   allow_outside,
                                   false,
                                   resolved,
                                   sizeof(resolved),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            return ai_tool_json_error(err_buf[0] ? err_buf : "invalid path", 0);
        }
    }

    coding_lsp_query_req_t req = {
        .workspace_root = ctx->workspace_root,
        .extra_writable_dirs = (const char* const*)ctx->extra_writable_dirs,
        .extra_writable_dir_count = ctx->extra_writable_dir_count,
        .sandbox_mode = ctx->sandbox_mode,
        .action = action,
        .resolved_path = resolved[0] ? resolved : NULL,
        .language = language,
        .line = line,
        .column = column,
        .symbol = symbol,
        .query = query,
        .direction = direction,
        .max_results = max_results > 0 ? max_results : 50,
        .offset = offset > 0 ? offset : 0,
        .cancel_token = ctx->cancel_token,
    };

    csilk_json_t* res = coding_lsp_query(&req);
    if (!res) {
        return ai_tool_json_error("lsp_query internal error", 0);
    }
    return ai_tool_json_serialize_free(res);
}
