#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/context/coding_memories.h"
#include "services/ai/tools/tool_helpers.h"

#include <stdio.h>
#include <string.h>

char*
coding_tool_exec_save_memory(const ai_tool_t*         tool,
                             const ai_tool_context_t* ctx,
                             const csilk_json_t*      args)
{
    (void)tool;
    const char* content = args ? csilk_json_get_string(args, "content") : NULL;
    const char* scope = args ? csilk_json_get_string(args, "scope") : "workspace";
    const char* category = args ? csilk_json_get_string(args, "category") : "general";
    bool        pinned = args ? (csilk_json_get_bool(args, "pinned") != 0) : false;
    if (!content || !content[0]) {
        return ai_tool_json_error("content is required", 0);
    }
    char id[32] = {0};
    char err[256] = {0};
    if (coding_memories_save(ctx ? ctx->workspace_root : NULL,
                             scope,
                             category,
                             content,
                             pinned,
                             id,
                             sizeof(id),
                             err,
                             sizeof(err)) != 0) {
        return ai_tool_json_error(err[0] ? err : "failed to save memory", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "id", id);
    csilk_json_add_string(res, "scope", (scope && strcmp(scope, "global") == 0) ? "global" : "workspace");
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_list_memories(const ai_tool_t*         tool,
                               const ai_tool_context_t* ctx,
                               const csilk_json_t*      args)
{
    (void)tool;
    bool include_global = args ? (csilk_json_get(args, "include_global")
                                      ? csilk_json_get_bool(args, "include_global") != 0
                                      : true)
                               : true;
    coding_memory_entry_t items[CODING_MEMORY_MAX_ENTRIES];
    size_t                cnt = 0;
    coding_memories_list(ctx ? ctx->workspace_root : NULL,
                         include_global,
                         items,
                         CODING_MEMORY_MAX_ENTRIES,
                         &cnt);
    csilk_json_t* res = csilk_json_object();
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", items[i].id);
        csilk_json_add_string(o, "scope", items[i].scope);
        csilk_json_add_string(o, "category", items[i].category);
        csilk_json_add_string(o, "content", items[i].content);
        csilk_json_add_bool(o, "pinned", items[i].pinned);
        csilk_json_add_item(arr, o);
    }
    csilk_json_add_array(res, "memories", arr);
    csilk_json_add_number(res, "count", (double)cnt);
    return ai_tool_json_serialize_free(res);
}

char*
coding_tool_exec_forget_memory(const ai_tool_t*         tool,
                               const ai_tool_context_t* ctx,
                               const csilk_json_t*      args)
{
    (void)tool;
    (void)ctx;
    const char* id = args ? csilk_json_get_string(args, "id") : NULL;
    if (!id || !id[0]) {
        return ai_tool_json_error("id is required", 0);
    }
    char err[256] = {0};
    if (coding_memories_delete(id, err, sizeof(err)) != 0) {
        return ai_tool_json_error(err[0] ? err : "failed to delete memory", 0);
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "id", id);
    return ai_tool_json_serialize_free(res);
}
