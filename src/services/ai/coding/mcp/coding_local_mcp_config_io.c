#include "services/ai/coding/mcp/coding_local_mcp_priv.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool
coding_lmcp_tool_is_allowed(const coding_lmcp_tool_filter_t* flt, const char* tool_name)
{
    if (!flt || !tool_name || !tool_name[0]) {
        return true;
    }
    if (flt->enabled_count > 0) {
        bool found = false;
        for (size_t i = 0; i < flt->enabled_count; i++) {
            if (strcmp(flt->enabled_tools[i], tool_name) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    for (size_t i = 0; i < flt->disabled_count; i++) {
        if (strcmp(flt->disabled_tools[i], tool_name) == 0) {
            return false;
        }
    }
    return true;
}

bool
coding_lmcp_get_pico_home(char* out, size_t cap)
{
    const char* env_home = getenv("PICO_AGENT_HOME");
    if (env_home && env_home[0]) {
        return snprintf(out, cap, "%s", env_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent", home) < (int)cap;
    }
    return false;
}

int
coding_lmcp_ensure_dir(const char* path)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

csilk_json_t*
coding_lmcp_read_json_file(const char* path)
{
    if (!path || !path[0]) {
        return NULL;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 1024 * 1024) {
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char*  buf = (char*)malloc(sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = fread(buf, 1, sz, fp);
    fclose(fp);
    buf[got] = '\0';
    csilk_json_t* doc = csilk_json_parse(buf);
    free(buf);
    return doc;
}

int
coding_lmcp_write_json_atomic(const char* path, const csilk_json_t* doc)
{
    size_t len = 0;
    char*  s = csilk_json_serialize_pretty(doc, &len);
    if (!s) {
        return -1;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp-%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        free(s);
        return -1;
    }
    FILE* fp = fopen(tmp, "wb");
    if (!fp) {
        free(s);
        return -1;
    }
    size_t w = fwrite(s, 1, len, fp);
    fputc('\n', fp);
    free(s);
    if (fclose(fp) != 0 || w != len) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

const mf_mcp_server_t*
coding_lmcp_find_server_by_name(const coding_lmcp_cfg_t* cfg, const char* name)
{
    for (size_t i = 0; i < cfg->count; i++) {
        if (strcmp(cfg->servers[i].name, name) == 0) {
            return &cfg->servers[i];
        }
    }
    return NULL;
}

size_t
coding_local_mcp_list_servers(const char*                     workspace_root,
                              coding_local_mcp_server_info_t* out,
                              size_t                          max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    size_t n = cfg.count < max_items ? cfg.count : max_items;
    for (size_t i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        snprintf(out[i].name, sizeof(out[i].name), "%s", cfg.servers[i].name);
        snprintf(out[i].transport,
                 sizeof(out[i].transport),
                 "%s",
                 cfg.servers[i].transport == MCP_TRANSPORT_HTTP ? "http" : "stdio");
        snprintf(out[i].target,
                 sizeof(out[i].target),
                 "%s",
                 cfg.servers[i].transport == MCP_TRANSPORT_HTTP ? cfg.servers[i].url
                                                                : cfg.servers[i].command);
        out[i].enabled = cfg.servers[i].enabled;
        out[i].lazy_startup = cfg.extras[i].lazy_startup || coding_local_mcp_is_lazy_startup();
        out[i].timeout_ms = cfg.servers[i].timeout_ms;
    }
    return n;
}

char*
coding_local_mcp_get_server_json(const char* workspace_root, const char* name)
{
    if (!name || !name[0]) {
        return NULL;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* s = coding_lmcp_find_server_by_name(&cfg, name);
    if (!s) {
        return NULL;
    }
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "name", s->name);
    csilk_json_add_string(o, "transport", s->transport == MCP_TRANSPORT_HTTP ? "http" : "stdio");
    if (s->transport == MCP_TRANSPORT_HTTP) {
        csilk_json_add_string(o, "url", s->url);
    } else {
        csilk_json_add_string(o, "command", s->command);
    }
    csilk_json_add_bool(o, "enabled", s->enabled);
    csilk_json_add_int(o, "timeout_ms", s->timeout_ms);
    if (s->args_json[0]) {
        csilk_json_t* a = csilk_json_parse(s->args_json);
        if (a) {
            csilk_json_add_object(o, "args", a);
        }
    }
    char* out = csilk_json_serialize_pretty(o, NULL);
    csilk_json_free(o);
    return out;
}
