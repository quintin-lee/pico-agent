#include "cli/app_server/app_server_priv.h"
#include "services/ai/coding/context/coding_memories.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
copy_mem_ws(app_server_t* srv, char* out, size_t cap)
{
    pthread_mutex_lock(&srv->state_lock);
    snprintf(out, cap, "%s", srv->workspace_root);
    pthread_mutex_unlock(&srv->state_lock);
}

void
app_srv_handle_memories_list(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    bool include_global = params ? (csilk_json_get(params, "include_global") ? csilk_json_get_bool(params, "include_global") != 0 : true) : true;
    char ws[PATH_MAX];
    copy_mem_ws(srv, ws, sizeof(ws));
    coding_memory_entry_t items[CODING_MEMORY_MAX_ENTRIES];
    size_t                cnt = 0;
    coding_memories_list(ws, include_global, items, CODING_MEMORY_MAX_ENTRIES, &cnt);

    csilk_json_t* res = csilk_json_object();
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < cnt; i++) {
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "id", items[i].id);
        csilk_json_add_string(o, "scope", items[i].scope);
        csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
        csilk_json_add_string(o, "category", items[i].category);
        csilk_json_add_string(o, "content", items[i].content);
        csilk_json_add_bool(o, "pinned", items[i].pinned);
        csilk_json_add_number(o, "updated_at", (double)items[i].updated_at);
        csilk_json_add_item(arr, o);
    }
    csilk_json_add_array(res, "memories", arr);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_memories_save(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* scope = params ? csilk_json_get_string(params, "scope") : "workspace";
    const char* category = params ? csilk_json_get_string(params, "category") : "general";
    const char* content = params ? csilk_json_get_string(params, "content") : NULL;
    bool        pinned = params ? (csilk_json_get_bool(params, "pinned") != 0) : false;
    char        ws[PATH_MAX];
    copy_mem_ws(srv, ws, sizeof(ws));
    char id[32] = {0};
    char err[256] = {0};
    if (coding_memories_save(ws, scope, category, content, pinned, id, sizeof(id), err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32602, err[0] ? err : "failed to save memory");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "id", id);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_memories_delete(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* mid = params ? csilk_json_get_string(params, "id") : NULL;
    char        err[256] = {0};
    if (coding_memories_delete(mid, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32602, err[0] ? err : "failed to delete memory");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    app_srv_send_result_with_id(srv, id_node, res);
}

void
app_srv_handle_memories_clear(app_server_t* srv, const csilk_json_t* id_node, const csilk_json_t* params)
{
    bool   include_global = params ? (csilk_json_get_bool(params, "include_global") != 0) : false;
    char   ws[PATH_MAX];
    size_t removed = 0;
    copy_mem_ws(srv, ws, sizeof(ws));
    char err[256] = {0};
    if (coding_memories_clear(ws, include_global, &removed, err, sizeof(err)) != 0) {
        app_srv_send_error_with_id(srv, id_node, -32000, err[0] ? err : "failed to clear memories");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_number(res, "removed", (double)removed);
    app_srv_send_result_with_id(srv, id_node, res);
}
