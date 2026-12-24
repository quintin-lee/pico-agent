#include "services/ai/coding/mcp/coding_local_mcp_priv.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* csilk_json_add_string() does not copy the key; a dynamic stack buffer must use the object-add path so csilk copies the key. */
static void
local_mcp_json_add_string_copy(csilk_json_t* obj, const char* key, const char* value)
{
    if (!obj || !key) {
        return;
    }
    csilk_json_t* item = csilk_json_string_new(value);
    if (!item) {
        return;
    }
    if (!csilk_json_add_object(obj, key, item)) {
        csilk_json_free(item);
    }
}

static bool
is_valid_server_name(const char* name)
{
    if (!name || !name[0] || strlen(name) >= 120) {
        return false;
    }
    for (const char* p = name; *p; p++) {
        if (*p == ':' || *p == '/' || *p == ' ' || *p == '\t' || *p == '\n') {
            return false;
        }
    }
    return true;
}

int
coding_local_mcp_add_server(const char*        name,
                            const char*        command_or_url,
                            const char* const* args,
                            size_t             arg_count,
                            bool               is_http,
                            char*              err_buf,
                            size_t             err_cap)
{
    return coding_local_mcp_add_server_ex(name,
                                          command_or_url,
                                          args,
                                          arg_count,
                                          is_http,
                                          NULL,
                                          0,
                                          NULL,
                                          0,
                                          15000,
                                          err_buf,
                                          err_cap);
}

int
coding_local_mcp_add_server_ex(const char*        name,
                               const char*        command_or_url,
                               const char* const* args,
                               size_t             arg_count,
                               bool               is_http,
                               const char* const* env_kvs,
                               size_t             env_count,
                               const char* const* header_kvs,
                               size_t             header_count,
                               int                timeout_ms,
                               char*              err_buf,
                               size_t             err_cap)
{
    if (!is_valid_server_name(name)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid server name");
        }
        return -1;
    }
    if (!command_or_url || !command_or_url[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "command or url is required");
        }
        return -1;
    }
    char pico_home[PATH_MAX];
    if (!coding_lmcp_get_pico_home(pico_home, sizeof(pico_home)) || coding_lmcp_ensure_dir(pico_home) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "cannot access PICO_AGENT_HOME");
        }
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/mcp.json", pico_home) >= (int)sizeof(path)) {
        return -1;
    }

    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    const csilk_json_t* src_map = NULL;
    if (doc && csilk_json_is_object(doc)) {
        src_map = csilk_json_get_object(doc, "mcp_servers");
        if (!src_map) {
            src_map = csilk_json_get_object(doc, "mcpServers");
        }
    }

    csilk_json_t* next_doc = csilk_json_object();
    csilk_json_t* next_map = csilk_json_object();
    if (src_map) {
        size_t n = csilk_json_object_size(src_map);
        for (size_t i = 0; i < n; i++) {
            const char*         k = csilk_json_object_key(src_map, i);
            const csilk_json_t* v = csilk_json_object_val(src_map, i);
            if (!k || !v || strcmp(k, name) == 0) {
                continue;
            }
            size_t vl = 0;
            char*  vs = csilk_json_serialize(v, &vl);
            if (vs) {
                csilk_json_t* cp = csilk_json_parse(vs);
                free(vs);
                if (cp) {
                    csilk_json_add_object(next_map, k, cp);
                }
            }
        }
    }
    csilk_json_free(doc);

    csilk_json_t* entry = csilk_json_object();
    if (is_http) {
        csilk_json_add_string(entry, "url", command_or_url);
    } else {
        csilk_json_add_string(entry, "command", command_or_url);
        if (args && arg_count > 0) {
            csilk_json_t* arr = csilk_json_array();
            for (size_t i = 0; i < arg_count; i++) {
                if (args[i]) {
                    csilk_json_array_append(arr, csilk_json_string_new(args[i]));
                }
            }
            csilk_json_add_array(entry, "args", arr);
        }
    }
    if (env_kvs && env_count > 0) {
        csilk_json_t* env_obj = csilk_json_object();
        for (size_t i = 0; i < env_count; i++) {
            if (!env_kvs[i]) {
                continue;
            }
            const char* eq = strchr(env_kvs[i], '=');
            if (!eq || eq == env_kvs[i]) {
                continue;
            }
            char k[128];
            size_t kl = (size_t)(eq - env_kvs[i]);
            if (kl >= sizeof(k)) {
                continue;
            }
            memcpy(k, env_kvs[i], kl);
            k[kl] = '\0';
            local_mcp_json_add_string_copy(env_obj, k, eq + 1);
        }
        csilk_json_add_object(entry, "env", env_obj);
    }
    if (header_kvs && header_count > 0) {
        csilk_json_t* hdr_obj = csilk_json_object();
        for (size_t i = 0; i < header_count; i++) {
            if (!header_kvs[i]) {
                continue;
            }
            const char* col = strchr(header_kvs[i], ':');
            if (!col || col == header_kvs[i]) {
                continue;
            }
            char k[128];
            size_t kl = (size_t)(col - header_kvs[i]);
            while (kl > 0 && (header_kvs[i][kl - 1] == ' ' || header_kvs[i][kl - 1] == '\t')) {
                kl--;
            }
            if (kl == 0 || kl >= sizeof(k)) {
                continue;
            }
            memcpy(k, header_kvs[i], kl);
            k[kl] = '\0';
            const char* val = col + 1;
            while (*val == ' ' || *val == '\t') {
                val++;
            }
            local_mcp_json_add_string_copy(hdr_obj, k, val);
        }
        csilk_json_add_object(entry, "headers", hdr_obj);
    }
    int eff_to = (timeout_ms > 0 && timeout_ms <= 120000) ? timeout_ms : 15000;
    csilk_json_add_bool(entry, "enabled", true);
    csilk_json_add_int(entry, "timeout_ms", eff_to);
    csilk_json_add_object(next_map, name, entry);
    csilk_json_add_object(next_doc, "mcp_servers", next_map);

    int rc = coding_lmcp_write_json_atomic(path, next_doc);
    csilk_json_free(next_doc);
    if (rc != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to write %s", path);
        }
        return -1;
    }
    coding_local_mcp_invalidate_cache();
    return 0;
}

int
coding_local_mcp_set_enabled(const char* name, bool enabled, char* err_buf, size_t err_cap)
{
    if (!name || !name[0]) {
        return -1;
    }
    char pico_home[PATH_MAX];
    if (!coding_lmcp_get_pico_home(pico_home, sizeof(pico_home))) {
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/mcp.json", pico_home) >= (int)sizeof(path)) {
        return -1;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    const csilk_json_t* src_map = doc ? csilk_json_get_object(doc, "mcp_servers") : NULL;
    if (!src_map && doc) {
        src_map = csilk_json_get_object(doc, "mcpServers");
    }
    if (!src_map) {
        csilk_json_free(doc);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server '%s' not found", name);
        }
        return -1;
    }
    csilk_json_t* next_doc = csilk_json_object();
    csilk_json_t* next_map = csilk_json_object();
    bool          found = false;
    size_t        n = csilk_json_object_size(src_map);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(src_map, i);
        const csilk_json_t* v = csilk_json_object_val(src_map, i);
        if (!k || !v) {
            continue;
        }
        if (strcmp(k, name) == 0 && csilk_json_is_object(v)) {
            found = true;
            csilk_json_t* ne = csilk_json_object();
            size_t        en = csilk_json_object_size(v);
            for (size_t j = 0; j < en; j++) {
                const char*         ek = csilk_json_object_key(v, j);
                const csilk_json_t* ev = csilk_json_object_val(v, j);
                if (!ek || !ev || strcmp(ek, "enabled") == 0) {
                    continue;
                }
                csilk_json_t* ecp = csilk_json_copy(ev);
                if (ecp) {
                    csilk_json_add_object(ne, ek, ecp);
                }
            }
            csilk_json_add_bool(ne, "enabled", enabled);
            csilk_json_add_object(next_map, k, ne);
        } else {
            csilk_json_t* cp = csilk_json_copy(v);
            if (cp) {
                csilk_json_add_object(next_map, k, cp);
            }
        }
    }
    csilk_json_free(doc);
    if (!found) {
        csilk_json_free(next_map);
        csilk_json_free(next_doc);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server '%s' not found in mcp.json", name);
        }
        return -1;
    }
    csilk_json_add_object(next_doc, "mcp_servers", next_map);
    int rc = coding_lmcp_write_json_atomic(path, next_doc);
    csilk_json_free(next_doc);
    if (rc != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to update %s", path);
        }
        return -1;
    }
    coding_local_mcp_invalidate_cache();
    return 0;
}

int
coding_local_mcp_remove_server(const char* name, char* err_buf, size_t err_cap)
{
    if (!name || !name[0]) {
        return -1;
    }
    char pico_home[PATH_MAX];
    if (!coding_lmcp_get_pico_home(pico_home, sizeof(pico_home))) {
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/mcp.json", pico_home) >= (int)sizeof(path)) {
        return -1;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server '%s' not found", name);
        }
        return -1;
    }
    const csilk_json_t* src_map = csilk_json_get_object(doc, "mcp_servers");
    if (!src_map) {
        src_map = csilk_json_get_object(doc, "mcpServers");
    }
    if (!src_map) {
        csilk_json_free(doc);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server '%s' not found", name);
        }
        return -1;
    }

    csilk_json_t* next_doc = csilk_json_object();
    csilk_json_t* next_map = csilk_json_object();
    bool          found = false;
    size_t        n = csilk_json_object_size(src_map);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(src_map, i);
        const csilk_json_t* v = csilk_json_object_val(src_map, i);
        if (!k || !v) {
            continue;
        }
        if (strcmp(k, name) == 0) {
            found = true;
            continue;
        }
        size_t vl = 0;
        char*  vs = csilk_json_serialize(v, &vl);
        if (vs) {
            csilk_json_t* cp = csilk_json_parse(vs);
            free(vs);
            if (cp) {
                csilk_json_add_object(next_map, k, cp);
            }
        }
    }
    csilk_json_free(doc);
    if (!found) {
        csilk_json_free(next_map);
        csilk_json_free(next_doc);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server '%s' not found in mcp.json", name);
        }
        return -1;
    }
    csilk_json_add_object(next_doc, "mcp_servers", next_map);
    int rc = coding_lmcp_write_json_atomic(path, next_doc);
    csilk_json_free(next_doc);
    if (rc != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to update %s", path);
        }
        return -1;
    }
    coding_local_mcp_invalidate_cache();
    return 0;
}
