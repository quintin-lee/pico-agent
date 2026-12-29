#include "services/ai/coding/compact/coding_compact_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ACTIVE_READ_MAX_FILES 64
#define ACTIVE_READ_PATH_CAP  256

typedef struct {
    char paths[ACTIVE_READ_MAX_FILES][ACTIVE_READ_PATH_CAP];
    size_t count;
} active_file_set_t;

static bool
is_edit_tool_name(const char* name)
{
    if (!name || !name[0]) {
        return false;
    }
    return strcmp(name, "apply_patch") == 0 || strcmp(name, "write_file") == 0 ||
           strcmp(name, "edit_file") == 0 || strcmp(name, "edit") == 0 ||
           strcmp(name, "write") == 0 || strcmp(name, "patch") == 0 ||
           strcmp(name, "replace_file_content") == 0 ||
           strcmp(name, "multi_replace_file_content") == 0 || strcmp(name, "create_file") == 0;
}

static bool
is_read_tool_name(const char* name)
{
    return name && (strcmp(name, "read_file") == 0 || strcmp(name, "read") == 0);
}

static void
normalize_path(const char* in, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!in) {
        return;
    }
    while (isspace((unsigned char)*in)) {
        in++;
    }
    char buf[ACTIVE_READ_PATH_CAP];
    size_t bi = 0;
    while (*in && !isspace((unsigned char)*in) && bi + 1 < sizeof(buf)) {
        char c = (*in == '\\') ? '/' : *in;
        buf[bi++] = c;
        in++;
    }
    buf[bi] = '\0';
    while (bi > 1 && buf[bi - 1] == '/') {
        buf[--bi] = '\0';
    }
    char* p = buf;
    while (p[0] == '.' && p[1] == '/' && p[2]) {
        p += 2;
    }
    snprintf(out, cap, "%s", p);
}

static bool
plain_path_arg(const csilk_json_t* obj, char* out, size_t cap)
{
    if (!obj || !csilk_json_is_object(obj)) {
        return false;
    }
    const char* keys[] = {"path", "file_path", "fs_path", "target_file"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char* p = csilk_json_get_string(obj, keys[i]);
        if (p && p[0]) {
            normalize_path(p, out, cap);
            return out[0] != '\0';
        }
    }
    return false;
}

static bool
extract_path_from_args(const char* args_json, char* out, size_t cap)
{
    out[0] = '\0';
    if (!args_json || !args_json[0]) {
        return false;
    }
    csilk_json_t* obj = csilk_json_parse(args_json);
    bool          ok = plain_path_arg(obj, out, cap);
    csilk_json_free(obj);
    return ok;
}

static bool
set_has_path(const active_file_set_t* set, const char* path)
{
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->paths[i], path) == 0) {
            return true;
        }
    }
    return false;
}

static void
set_add_path(active_file_set_t* set, const char* path)
{
    if (!set || !path || !path[0] || set_has_path(set, path) ||
        set->count >= ACTIVE_READ_MAX_FILES) {
        return;
    }
    snprintf(set->paths[set->count], ACTIVE_READ_PATH_CAP, "%s", path);
    set->count++;
}

static int
set_find_path(const active_file_set_t* set, const char* path)
{
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->paths[i], path) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* -------------------------------------------------------------------------- */
/* AI-message history                                                         */
/* -------------------------------------------------------------------------- */

static bool
resolve_ai_call(const csilk_ai_message_t* msgs,
                size_t                   upto,
                const char*              call_id,
                char*                    out_name,
                size_t                   name_cap,
                char*                    out_path,
                size_t                   path_cap)
{
    if (!call_id || !call_id[0]) {
        return false;
    }
    for (size_t k = upto; k > 0; k--) {
        const csilk_ai_message_t* m = &msgs[k - 1];
        for (size_t j = 0; j < m->tool_call_count; j++) {
            const csilk_ai_tool_call_t* tc = &m->tool_calls[j];
            if (!tc->id || strcmp(tc->id, call_id) != 0) {
                continue;
            }
            if (out_name && name_cap > 0) {
                snprintf(out_name, name_cap, "%s", tc->name ? tc->name : "");
            }
            if (out_path && path_cap > 0) {
                out_path[0] = '\0';
                extract_path_from_args(tc->arguments, out_path, path_cap);
            }
            return true;
        }
    }
    return false;
}

bool*
coding_compact_active_read_exempt_ai(const csilk_ai_message_t* msgs, size_t mc, size_t hot_start)
{
    if (!msgs || mc == 0) {
        return NULL;
    }
    bool* exempt = (bool*)calloc(mc, sizeof(bool));
    if (!exempt) {
        return NULL;
    }
    active_file_set_t active;
    memset(&active, 0, sizeof(active));
    if (hot_start > mc) {
        hot_start = mc;
    }
    for (size_t i = hot_start; i < mc; i++) {
        const csilk_ai_message_t* m = &msgs[i];
        for (size_t j = 0; j < m->tool_call_count; j++) {
            const csilk_ai_tool_call_t* tc = &m->tool_calls[j];
            if (!is_edit_tool_name(tc->name)) {
                continue;
            }
            char path[ACTIVE_READ_PATH_CAP];
            if (extract_path_from_args(tc->arguments, path, sizeof(path))) {
                set_add_path(&active, path);
            }
        }
    }
    if (active.count == 0) {
        return exempt;
    }
    size_t latest[ACTIVE_READ_MAX_FILES];
    for (size_t k = 0; k < ACTIVE_READ_MAX_FILES; k++) {
        latest[k] = (size_t)-1;
    }
    for (size_t i = 0; i < mc; i++) {
        const csilk_ai_message_t* m = &msgs[i];
        if (!m->role || strcmp(m->role, "tool") != 0 || !m->tool_call_id || !m->content) {
            continue;
        }
        if (strncmp(m->content, "artifact://", 11) == 0 || strstr(m->content, "[Verbatim archive]")) {
            continue;
        }
        char   name[64];
        char   path[ACTIVE_READ_PATH_CAP];
        if (!resolve_ai_call(msgs, i, m->tool_call_id, name, sizeof(name), path, sizeof(path))) {
            continue;
        }
        if (!is_read_tool_name(name) || !path[0]) {
            continue;
        }
        int slot = set_find_path(&active, path);
        if (slot >= 0) {
            latest[slot] = i;
        }
    }
    for (size_t k = 0; k < active.count; k++) {
        if (latest[k] != (size_t)-1 && latest[k] < mc) {
            exempt[latest[k]] = true;
        }
    }
    return exempt;
}

/* -------------------------------------------------------------------------- */
/* JSON history                                                               */
/* -------------------------------------------------------------------------- */

static bool
json_tool_call_fields(const csilk_json_t* tc, const char** out_name, const char** out_args)
{
    if (!tc) {
        return false;
    }
    const char* name = csilk_json_get_string(tc, "name");
    const char* args = csilk_json_get_string(tc, "arguments");
    const csilk_json_t* fn = csilk_json_get_object(tc, "function");
    if (fn) {
        if (!name) {
            name = csilk_json_get_string(fn, "name");
        }
        if (!args) {
            args = csilk_json_get_string(fn, "arguments");
        }
    }
    if (out_name) {
        *out_name = name;
    }
    if (out_args) {
        *out_args = args;
    }
    return name != NULL;
}

static bool
resolve_json_call(const csilk_json_t* old,
                  size_t              upto,
                  const char*         call_id,
                  char*               out_name,
                  size_t              name_cap,
                  char*               out_path,
                  size_t              path_cap)
{
    if (!old || !call_id || !call_id[0]) {
        return false;
    }
    for (size_t k = upto; k > 0; k--) {
        const csilk_json_t* m = csilk_json_array_get(old, k - 1);
        const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
        if (!tcs || !csilk_json_is_array(tcs)) {
            continue;
        }
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn; j++) {
            const csilk_json_t* tc = csilk_json_array_get(tcs, j);
            const char*         id = tc ? csilk_json_get_string(tc, "id") : NULL;
            if (!id || strcmp(id, call_id) != 0) {
                continue;
            }
            const char* name = NULL;
            const char* args = NULL;
            json_tool_call_fields(tc, &name, &args);
            if (out_name && name_cap > 0) {
                snprintf(out_name, name_cap, "%s", name ? name : "");
            }
            if (out_path && path_cap > 0) {
                out_path[0] = '\0';
                extract_path_from_args(args, out_path, path_cap);
            }
            return name != NULL;
        }
    }
    return false;
}

bool*
coding_compact_active_read_exempt_json(const csilk_json_t* old, size_t n, size_t hot_start)
{
    if (!old || n == 0) {
        return NULL;
    }
    bool* exempt = (bool*)calloc(n, sizeof(bool));
    if (!exempt) {
        return NULL;
    }
    active_file_set_t active;
    memset(&active, 0, sizeof(active));
    if (hot_start > n) {
        hot_start = n;
    }
    for (size_t i = hot_start; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const csilk_json_t* tcs = m ? csilk_json_get_array(m, "tool_calls") : NULL;
        if (!tcs || !csilk_json_is_array(tcs)) {
            continue;
        }
        size_t tn = csilk_json_array_size(tcs);
        for (size_t j = 0; j < tn; j++) {
            const char* name = NULL;
            const char* args = NULL;
            if (!json_tool_call_fields(csilk_json_array_get(tcs, j), &name, &args) ||
                !is_edit_tool_name(name)) {
                continue;
            }
            char path[ACTIVE_READ_PATH_CAP];
            if (extract_path_from_args(args, path, sizeof(path))) {
                set_add_path(&active, path);
            }
        }
    }
    if (active.count == 0) {
        return exempt;
    }
    size_t latest[ACTIVE_READ_MAX_FILES];
    for (size_t k = 0; k < ACTIVE_READ_MAX_FILES; k++) {
        latest[k] = (size_t)-1;
    }
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* m = csilk_json_array_get(old, i);
        const char*         role = m ? csilk_json_get_string(m, "role") : NULL;
        const char*         content = m ? csilk_json_get_string(m, "content") : NULL;
        const char*         tcid = m ? csilk_json_get_string(m, "tool_call_id") : NULL;
        if (!role || strcmp(role, "tool") != 0 || !tcid || !content) {
            continue;
        }
        if (strncmp(content, "artifact://", 11) == 0 || strstr(content, "[Verbatim archive]")) {
            continue;
        }
        char name[64];
        char path[ACTIVE_READ_PATH_CAP];
        if (!resolve_json_call(old, i, tcid, name, sizeof(name), path, sizeof(path))) {
            const char* direct = csilk_json_get_string(m, "name");
            if (direct) {
                snprintf(name, sizeof(name), "%s", direct);
            }
        }
        /* Resolve path if direct name was used or resolve failed path. */
        if (!path[0]) {
            const char* dam = csilk_json_get_string(m, "arguments");
            extract_path_from_args(dam, path, sizeof(path));
        }
        if (!is_read_tool_name(name) || !path[0]) {
            continue;
        }
        int slot = set_find_path(&active, path);
        if (slot >= 0) {
            latest[slot] = i;
        }
    }
    for (size_t k = 0; k < active.count; k++) {
        if (latest[k] != (size_t)-1 && latest[k] < n) {
            exempt[latest[k]] = true;
        }
    }
    return exempt;
}
