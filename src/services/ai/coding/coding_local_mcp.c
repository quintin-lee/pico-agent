#include "cli/coding_config.h"
#include "services/ai/coding/coding_local_mcp.h"
#include "services/ai/tools/mcp/mcp_client.h"
#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOCAL_MCP_MAX_SERVERS 32
#define LOCAL_MCP_MAX_TOOL_FILTERS 32
#define LOCAL_MCP_LLM_TOOL_NAME_MAX 64

/* csilk_json_add_string() 不复制 key，动态栈缓冲需要用对象添加路径让 csilk 复制 key。 */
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

typedef struct {
    char llm_name[LOCAL_MCP_LLM_TOOL_NAME_MAX + 1];
    char server_name[128];
    char tool_name[128];
} local_mcp_tool_entry_t;

typedef struct {
    char   enabled_tools[LOCAL_MCP_MAX_TOOL_FILTERS][128];
    size_t enabled_count;
    char   disabled_tools[LOCAL_MCP_MAX_TOOL_FILTERS][128];
    size_t disabled_count;
} local_mcp_tool_filter_t;

typedef struct {
    mf_mcp_server_t         servers[LOCAL_MCP_MAX_SERVERS];
    local_mcp_tool_filter_t filters[LOCAL_MCP_MAX_SERVERS];
    size_t                  count;
    char                    fingerprint[512];
} local_mcp_cfg_t;

static bool
local_mcp_tool_is_allowed(const local_mcp_tool_filter_t* flt, const char* tool_name)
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

typedef struct {
    bool                    valid;
    char                    workspace_root[PATH_MAX];
    char                    fingerprint[512];
    csilk_ai_tool_t*        tools;
    local_mcp_tool_entry_t* entries;
    size_t                  count;
} local_mcp_cache_t;

static pthread_mutex_t   s_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static local_mcp_cache_t s_cache;
static atomic_bool       s_mcp_pool_enabled = true;

void
coding_local_mcp_set_pool_enabled(bool enabled)
{
    atomic_store(&s_mcp_pool_enabled, enabled);
    if (!enabled) {
        (void)mf_mcp_stdio_pool_shutdown();
    }
}

bool
coding_local_mcp_is_pool_enabled(void)
{
    return atomic_load(&s_mcp_pool_enabled);
}

static int64_t
local_mcp_pool_server_id(const mf_mcp_server_t* srv)
{
    uint64_t    h = 1469598103934665603ULL;
    const char* parts[4] = {
        srv ? srv->name : "",
        srv ? srv->command : "",
        srv ? srv->args_json : "",
        srv ? srv->env_json : "",
    };
    for (int i = 0; i < 4; i++) {
        const unsigned char* p = (const unsigned char*)(parts[i] ? parts[i] : "");
        while (*p) {
            h ^= *p++;
            h *= 1099511628211ULL;
        }
        h ^= 0x1f;
        h *= 1099511628211ULL;
    }
    return (int64_t)((h & 0x7FFFFFFFFFFFFFFFULL) | 1ULL);
}

static bool
get_pico_home(char* out, size_t cap)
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

static int
ensure_dir(const char* path)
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

static csilk_json_t*
read_json_file(const char* path)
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

static int
write_json_atomic(const char* path, const csilk_json_t* doc)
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

static void
append_file_stat_fp(char* fp_buf, size_t cap, const char* path)
{
    struct stat st;
    size_t      cur = strlen(fp_buf);
    if (cur + 64 >= cap) {
        return;
    }
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        snprintf(fp_buf + cur,
                 cap - cur,
                 "%lld:%lld;",
                 (long long)st.st_mtime,
                 (long long)st.st_size);
    } else {
        snprintf(fp_buf + cur, cap - cur, "-;");
    }
}

static void
serialize_node_into(const csilk_json_t* node, char* out, size_t cap)
{
    out[0] = '\0';
    if (!node) {
        return;
    }
    size_t len = 0;
    char*  s = csilk_json_serialize(node, &len);
    if (s) {
        snprintf(out, cap, "%s", s);
        free(s);
    }
}

static void
expand_env_refs(const char* src, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    size_t pos = 0;
    for (const char* p = src ? src : ""; *p && pos + 1 < cap;) {
        if (p[0] == '$' && p[1] == '{') {
            const char* end = strchr(p + 2, '}');
            if (end && end > p + 2 && (size_t)(end - (p + 2)) < 128) {
                char vname[128];
                size_t vlen = (size_t)(end - (p + 2));
                memcpy(vname, p + 2, vlen);
                vname[vlen] = '\0';
                const char* val = getenv(vname);
                if (val) {
                    size_t rlen = strlen(val);
                    size_t take = (pos + rlen < cap) ? rlen : (cap - 1 - pos);
                    memcpy(out + pos, val, take);
                    pos += take;
                }
                p = end + 1;
                continue;
            }
        }
        out[pos++] = *p++;
    }
    out[pos] = '\0';
}

static void
merge_servers_object(const csilk_json_t* map, local_mcp_cfg_t* cfg)
{
    if (!map || !csilk_json_is_object(map)) {
        return;
    }
    size_t n = csilk_json_object_size(map);
    for (size_t i = 0; i < n; i++) {
        const char*         name = csilk_json_object_key(map, i);
        const csilk_json_t* entry = csilk_json_object_val(map, i);
        if (!name || !name[0] || !entry || !csilk_json_is_object(entry)) {
            continue;
        }
        if (strchr(name, ':') != NULL) {
            continue; /* ':' is reserved delimiter in qualified tool names */
        }
        const char* cmd = csilk_json_get_string(entry, "command");
        const char* url = csilk_json_get_string(entry, "url");
        if ((!cmd || !cmd[0]) && (!url || !url[0])) {
            continue;
        }

        size_t slot = cfg->count;
        for (size_t j = 0; j < cfg->count; j++) {
            if (strcmp(cfg->servers[j].name, name) == 0) {
                slot = j;
                break;
            }
        }
        if (slot >= LOCAL_MCP_MAX_SERVERS) {
            continue;
        }
        mf_mcp_server_t* s = &cfg->servers[slot];
        memset(s, 0, sizeof(*s));
        memset(&cfg->filters[slot], 0, sizeof(cfg->filters[slot]));
        s->id = (int64_t)(slot + 1);
        s->user_id = 1;
        snprintf(s->name, sizeof(s->name), "%s", name);
        if (cmd && cmd[0]) {
            s->transport = MCP_TRANSPORT_STDIO;
            snprintf(s->command, sizeof(s->command), "%s", cmd);
        } else {
            s->transport = MCP_TRANSPORT_HTTP;
            snprintf(s->url, sizeof(s->url), "%s", url);
        }
        const csilk_json_t* args_n = csilk_json_get_array(entry, "args");
        if (args_n) {
            serialize_node_into(args_n, s->args_json, sizeof(s->args_json));
        }
        const csilk_json_t* env_vars_n = csilk_json_get_array(entry, "env_vars");
        const csilk_json_t* env_n = csilk_json_get_object(entry, "env");
        if (env_vars_n || env_n) {
            csilk_json_t* merged_env = csilk_json_object();
            if (env_vars_n && csilk_json_is_array(env_vars_n)) {
                size_t vn = csilk_json_array_size(env_vars_n);
                for (size_t vi = 0; vi < vn; vi++) {
                    const char* vname = csilk_json_string_value(csilk_json_array_get(env_vars_n, vi));
                    if (!vname || !vname[0]) {
                        continue;
                    }
                    const char* val = getenv(vname);
                    if (val) {
                        csilk_json_add_string(merged_env, vname, val);
                    }
                }
            }
            if (env_n && csilk_json_is_object(env_n)) {
                size_t en_sz = csilk_json_object_size(env_n);
                for (size_t ei = 0; ei < en_sz; ei++) {
                    const char*         ek = csilk_json_object_key(env_n, ei);
                    const csilk_json_t* ev = csilk_json_object_val(env_n, ei);
                    const char*         evs = ev ? csilk_json_string_value(ev) : NULL;
                    if (!ek || !evs) {
                        continue;
                    }
                    char buf[1024];
                    expand_env_refs(evs, buf, sizeof(buf));
                    csilk_json_add_string(merged_env, ek, buf);
                }
            }
            serialize_node_into(merged_env, s->env_json, sizeof(s->env_json));
            csilk_json_free(merged_env);
        }
        const csilk_json_t* et_n = csilk_json_get_array(entry, "enabled_tools");
        if (et_n && csilk_json_is_array(et_n)) {
            size_t en_c = csilk_json_array_size(et_n);
            for (size_t ei = 0; ei < en_c && cfg->filters[slot].enabled_count < LOCAL_MCP_MAX_TOOL_FILTERS; ei++) {
                const char* tn = csilk_json_string_value(csilk_json_array_get(et_n, ei));
                if (tn && tn[0]) {
                    snprintf(cfg->filters[slot].enabled_tools[cfg->filters[slot].enabled_count++], 128, "%s", tn);
                }
            }
        }
        const csilk_json_t* dt_n = csilk_json_get_array(entry, "disabled_tools");
        if (dt_n && csilk_json_is_array(dt_n)) {
            size_t dn_c = csilk_json_array_size(dt_n);
            for (size_t di = 0; di < dn_c && cfg->filters[slot].disabled_count < LOCAL_MCP_MAX_TOOL_FILTERS; di++) {
                const char* tn = csilk_json_string_value(csilk_json_array_get(dt_n, di));
                if (tn && tn[0]) {
                    snprintf(cfg->filters[slot].disabled_tools[cfg->filters[slot].disabled_count++], 128, "%s", tn);
                }
            }
        }
        const csilk_json_t* hdr_n = csilk_json_get_object(entry, "headers");
        if (!hdr_n) {
            hdr_n = csilk_json_get_object(entry, "http_headers");
        }
        const char* bearer_env = csilk_json_get_string(entry, "bearer_token_env_var");
        if (hdr_n || (bearer_env && bearer_env[0])) {
            csilk_json_t* merged_hdr = csilk_json_object();
            bool          has_auth = false;
            if (hdr_n && csilk_json_is_object(hdr_n)) {
                size_t hn = csilk_json_object_size(hdr_n);
                for (size_t hi = 0; hi < hn; hi++) {
                    const char*         hk = csilk_json_object_key(hdr_n, hi);
                    const csilk_json_t* hv = csilk_json_object_val(hdr_n, hi);
                    const char*         vs = hv ? csilk_json_string_value(hv) : NULL;
                    if (!hk || !vs) {
                        continue;
                    }
                    if (strcasecmp(hk, "Authorization") == 0) {
                        has_auth = true;
                    }
                    char buf[1024];
                    expand_env_refs(vs, buf, sizeof(buf));
                    csilk_json_add_string(merged_hdr, hk, buf);
                }
            }
            if (!has_auth && bearer_env && bearer_env[0]) {
                char ref[256];
                char buf[1024];
                snprintf(ref, sizeof(ref), "Bearer ${%s}", bearer_env);
                expand_env_refs(ref, buf, sizeof(buf));
                csilk_json_add_string(merged_hdr, "Authorization", buf);
            }
            serialize_node_into(merged_hdr, s->headers_json, sizeof(s->headers_json));
            csilk_json_free(merged_hdr);
        }
        const csilk_json_t* en = csilk_json_get(entry, "enabled");
        s->enabled = en ? csilk_json_as_bool(en, true) : true;
        const csilk_json_t* to = csilk_json_get(entry, "timeout_ms");
        int tmo = 0;
        if (to) {
            tmo = (int)csilk_json_as_int64(to, 15000);
        } else {
            const csilk_json_t* tsec = csilk_json_get(entry, "tool_timeout_sec");
            if (!tsec) {
                tsec = csilk_json_get(entry, "startup_timeout_sec");
            }
            if (tsec) {
                tmo = (int)(csilk_json_number_value(tsec) * 1000.0);
            } else {
                tmo = 15000;
            }
        }
        s->timeout_ms = (tmo > 0 && tmo <= 120000) ? tmo : 15000;

        if (slot == cfg->count) {
            cfg->count++;
        }
    }
}

static void
load_mcp_from_file(const char* path, bool is_config_json, local_mcp_cfg_t* cfg)
{
    append_file_stat_fp(cfg->fingerprint, sizeof(cfg->fingerprint), path);
    csilk_json_t* doc = read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return;
    }
    const csilk_json_t* map = csilk_json_get_object(doc, "mcp_servers");
    if (!map) {
        map = csilk_json_get_object(doc, "mcpServers");
    }
    if (map) {
        merge_servers_object(map, cfg);
    } else if (!is_config_json) {
        merge_servers_object(doc, cfg);
    }
    csilk_json_free(doc);
}

static void
load_mcp_from_toml(const char* path, local_mcp_cfg_t* cfg)
{
    append_file_stat_fp(cfg->fingerprint, sizeof(cfg->fingerprint), path);
    csilk_json_t* doc = pico_coding_toml_parse_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return;
    }
    const csilk_json_t* map = csilk_json_get_object(doc, "mcp_servers");
    if (!map) {
        map = csilk_json_get_object(doc, "mcpServers");
    }
    if (map) {
        merge_servers_object(map, cfg);
    }
    csilk_json_free(doc);
}

static void
load_all_servers(const char* workspace_root, local_mcp_cfg_t* cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    char pico_home[PATH_MAX];
    char path[PATH_MAX];
    if (!getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        if (home && home[0] &&
            snprintf(path, sizeof(path), "%s/.codex/config.toml", home) < (int)sizeof(path)) {
            load_mcp_from_toml(path, cfg);
        }
    }
    if (get_pico_home(pico_home, sizeof(pico_home))) {
        if (snprintf(path, sizeof(path), "%s/config.toml", pico_home) < (int)sizeof(path)) {
            load_mcp_from_toml(path, cfg);
        }
        if (snprintf(path, sizeof(path), "%s/mcp.json", pico_home) < (int)sizeof(path)) {
            load_mcp_from_file(path, false, cfg);
        }
        if (snprintf(path, sizeof(path), "%s/config.json", pico_home) < (int)sizeof(path)) {
            load_mcp_from_file(path, true, cfg);
        }
    }
    if (workspace_root && workspace_root[0] &&
        !pico_coding_config_is_workspace_restricted(workspace_root)) {
        if (snprintf(path, sizeof(path), "%s/.codex/config.toml", workspace_root) <
            (int)sizeof(path)) {
            load_mcp_from_toml(path, cfg);
        }
        if (snprintf(path, sizeof(path), "%s/.pico-agent/config.toml", workspace_root) <
            (int)sizeof(path)) {
            load_mcp_from_toml(path, cfg);
        }
        if (snprintf(path, sizeof(path), "%s/.pico-agent/mcp.json", workspace_root) <
            (int)sizeof(path)) {
            load_mcp_from_file(path, false, cfg);
        }
        if (snprintf(path, sizeof(path), "%s/.pico-agent/config.json", workspace_root) <
            (int)sizeof(path)) {
            load_mcp_from_file(path, true, cfg);
        }
    }
}

static const mf_mcp_server_t*
find_server_by_name(const local_mcp_cfg_t* cfg, const char* name)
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
    local_mcp_cfg_t cfg;
    load_all_servers(workspace_root, &cfg);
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
        out[i].timeout_ms = cfg.servers[i].timeout_ms;
    }
    return n;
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
    if (!get_pico_home(pico_home, sizeof(pico_home)) || ensure_dir(pico_home) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "cannot access PICO_AGENT_HOME");
        }
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/mcp.json", pico_home) >= (int)sizeof(path)) {
        return -1;
    }

    csilk_json_t* doc = read_json_file(path);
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

    int rc = write_json_atomic(path, next_doc);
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
    if (!get_pico_home(pico_home, sizeof(pico_home))) {
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/mcp.json", pico_home) >= (int)sizeof(path)) {
        return -1;
    }
    csilk_json_t* doc = read_json_file(path);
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
    int rc = write_json_atomic(path, next_doc);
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

char*
coding_local_mcp_get_server_json(const char* workspace_root, const char* name)
{
    if (!name || !name[0]) {
        return NULL;
    }
    local_mcp_cfg_t cfg;
    load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* s = find_server_by_name(&cfg, name);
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

int
coding_local_mcp_remove_server(const char* name, char* err_buf, size_t err_cap)
{
    if (!name || !name[0]) {
        return -1;
    }
    char pico_home[PATH_MAX];
    if (!get_pico_home(pico_home, sizeof(pico_home))) {
        return -1;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/mcp.json", pico_home) >= (int)sizeof(path)) {
        return -1;
    }
    csilk_json_t* doc = read_json_file(path);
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
    int rc = write_json_atomic(path, next_doc);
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
coding_local_mcp_test_server(const char* workspace_root,
                             const char* name,
                             size_t*     out_tool_count,
                             char*       err_buf,
                             size_t      err_cap)
{
    if (out_tool_count) {
        *out_tool_count = 0;
    }
    local_mcp_cfg_t cfg;
    load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* srv = find_server_by_name(&cfg, name);
    if (!srv) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found", name ? name : "");
        }
        return -1;
    }
    mf_mcp_client_t* client = mf_mcp_client_new(srv);
    if (!client) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to allocate MCP client");
        }
        return -1;
    }
    char ierr[512] = {0};
    if (mf_mcp_client_initialize(client, ierr, sizeof(ierr)) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s", ierr[0] ? ierr : "MCP initialize failed");
        }
        mf_mcp_client_free(client);
        return -1;
    }
    mf_mcp_server_tool_t* tools = NULL;
    size_t                tcnt = 0;
    if (mf_mcp_client_list_tools(client, srv->id, 1, &tools, &tcnt) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf,
                     err_cap,
                     "%s",
                     client->last_error[0] ? client->last_error : "MCP tools/list failed");
        }
        mf_mcp_client_free(client);
        return -1;
    }
    size_t filtered_cnt = 0;
    size_t srv_idx = (size_t)(srv - cfg.servers);
    for (size_t j = 0; j < tcnt; j++) {
        if (local_mcp_tool_is_allowed(&cfg.filters[srv_idx], tools[j].tool_name)) {
            filtered_cnt++;
        }
    }
    free(tools);
    mf_mcp_client_free(client);
    if (out_tool_count) {
        *out_tool_count = filtered_cnt;
    }
    return 0;
}

static csilk_ai_tool_t*
clone_tools_array(const csilk_ai_tool_t* src, size_t count)
{
    if (!src || count == 0) {
        return NULL;
    }
    csilk_ai_tool_t* dst = (csilk_ai_tool_t*)calloc(count, sizeof(csilk_ai_tool_t));
    if (!dst) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        dst[i].type = "function";
        dst[i].function.name = strdup(src[i].function.name ? src[i].function.name : "");
        dst[i].function.description =
            strdup(src[i].function.description ? src[i].function.description : "");
        if (src[i].function.parameters_json) {
            size_t sl = 0;
            char*  ss = csilk_json_serialize((csilk_json_t*)src[i].function.parameters_json, &sl);
            if (ss) {
                dst[i].function.parameters_json = csilk_json_parse(ss);
                free(ss);
            }
        }
        if (!dst[i].function.parameters_json) {
            dst[i].function.parameters_json = csilk_json_object();
        }
    }
    return dst;
}

void
coding_local_mcp_free_tools(csilk_ai_tool_t* tools, size_t count)
{
    if (!tools) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free((void*)tools[i].function.name);
        free((void*)tools[i].function.description);
        if (tools[i].function.parameters_json) {
            csilk_json_free((csilk_json_t*)tools[i].function.parameters_json);
        }
    }
    free(tools);
}

static bool
local_mcp_is_valid_fn_char(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-';
}

static void
local_mcp_sanitize_segment(const char* src, char* dst, size_t dst_cap, const char* fallback)
{
    if (!dst || dst_cap == 0) {
        return;
    }
    const char* raw = (src && src[0]) ? src : (fallback ? fallback : "item");
    size_t      di = 0;
    for (const char* p = raw; *p && di + 1 < dst_cap; p++) {
        unsigned char c = (unsigned char)*p;
        dst[di++] = local_mcp_is_valid_fn_char(c) ? (char)c : '_';
    }
    if (di == 0 && fallback) {
        snprintf(dst, dst_cap, "%s", fallback);
        return;
    }
    dst[di] = '\0';
}

static uint32_t
local_mcp_fnv1a_32_pair(const char* a, const char* b)
{
    uint32_t    h = 2166136261U;
    const char* parts[2] = {a ? a : "", b ? b : ""};
    for (int i = 0; i < 2; i++) {
        const unsigned char* p = (const unsigned char*)parts[i];
        while (*p) {
            h ^= *p++;
            h *= 16777619U;
        }
        if (i == 0) {
            h ^= 0x1fU;
            h *= 16777619U;
        }
    }
    return h;
}

static void
local_mcp_format_llm_name(const char* server_name,
                          const char* tool_name,
                          bool        force_hash,
                          unsigned    collision_seq,
                          char*       out,
                          size_t      out_cap)
{
    if (!out || out_cap == 0) {
        return;
    }
    char s_san[128];
    char t_san[128];
    local_mcp_sanitize_segment(server_name, s_san, sizeof(s_san), "server");
    local_mcp_sanitize_segment(tool_name, t_san, sizeof(t_san), "tool");

    char full[320];
    int  n = snprintf(full, sizeof(full), "mcp_local__%s__%s", s_san, t_san);
    if (n < 0) {
        out[0] = '\0';
        return;
    }
    size_t full_len = (size_t)n < sizeof(full) ? (size_t)n : sizeof(full) - 1;
    size_t max_len = LOCAL_MCP_LLM_TOOL_NAME_MAX;
    if (out_cap - 1 < max_len) {
        max_len = out_cap - 1;
    }
    if (!force_hash && collision_seq == 0 && full_len <= max_len) {
        memcpy(out, full, full_len);
        out[full_len] = '\0';
        return;
    }

    uint32_t h = local_mcp_fnv1a_32_pair(server_name, tool_name);
    char     suffix[24];
    int      sn = (collision_seq == 0) ? snprintf(suffix, sizeof(suffix), "_%08x", h)
                                       : snprintf(suffix, sizeof(suffix), "_%08x_%u", h, collision_seq);
    size_t   slen = (sn > 0) ? ((size_t)sn < sizeof(suffix) ? (size_t)sn : sizeof(suffix) - 1) : 0;
    if (slen >= out_cap) {
        out[0] = '\0';
        return;
    }
    size_t plen = max_len > slen ? (max_len - slen) : 0;
    if (plen > full_len) {
        plen = full_len;
    }
    char prefix[LOCAL_MCP_LLM_TOOL_NAME_MAX + 1];
    memcpy(prefix, full, plen);
    prefix[plen] = '\0';
    memcpy(out, prefix, plen);
    memcpy(out + plen, suffix, slen);
    out[plen + slen] = '\0';
}

/* HTTP MCP session pool (preserves Mcp-Session-Id across calls) */
#define LOCAL_MCP_HTTP_POOL_MAX 16
#define LOCAL_MCP_HTTP_POOL_TTL 1800

typedef struct {
    bool             used;
    bool             in_use;
    char             key[512];
    int64_t          last_used;
    mf_mcp_client_t* client;
} http_pool_slot_t;

static pthread_mutex_t  s_http_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static http_pool_slot_t s_http_pool[LOCAL_MCP_HTTP_POOL_MAX];

static void
http_pool_key(const mf_mcp_server_t* srv, char* out, size_t cap)
{
    uint64_t h = 1469598103934665603ULL;
    const char* p = srv->headers_json;
    while (p && *p) {
        h ^= (unsigned char)*p++;
        h *= 1099511628211ULL;
    }
    snprintf(out, cap, "%s|%s|%016llx", srv->name, srv->url, (unsigned long long)h);
}

static void
http_pool_shutdown(void)
{
    pthread_mutex_lock(&s_http_pool_lock);
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (s_http_pool[i].used && !s_http_pool[i].in_use) {
            mf_mcp_client_free(s_http_pool[i].client);
            memset(&s_http_pool[i], 0, sizeof(s_http_pool[i]));
        } else if (s_http_pool[i].used) {
            s_http_pool[i].key[0] = '\0'; /* mark stale for free on release */
        }
    }
    pthread_mutex_unlock(&s_http_pool_lock);
}

static mf_mcp_client_t*
http_pool_acquire(const mf_mcp_server_t* srv, char* out_err, size_t err_cap)
{
    char key[512];
    http_pool_key(srv, key, sizeof(key));
    int64_t now = (int64_t)time(NULL);

    pthread_mutex_lock(&s_http_pool_lock);
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (!s_http_pool[i].used || s_http_pool[i].in_use) {
            continue;
        }
        if (now - s_http_pool[i].last_used > LOCAL_MCP_HTTP_POOL_TTL) {
            mf_mcp_client_free(s_http_pool[i].client);
            memset(&s_http_pool[i], 0, sizeof(s_http_pool[i]));
            continue;
        }
        if (strcmp(s_http_pool[i].key, key) == 0) {
            s_http_pool[i].in_use = true;
            s_http_pool[i].last_used = now;
            mf_mcp_client_t* c = s_http_pool[i].client;
            pthread_mutex_unlock(&s_http_pool_lock);
            return c;
        }
    }
    pthread_mutex_unlock(&s_http_pool_lock);

    mf_mcp_client_t* fresh = mf_mcp_client_new(srv);
    if (!fresh) {
        if (out_err && err_cap > 0) {
            snprintf(out_err, err_cap, "failed to allocate local MCP HTTP client");
        }
        return NULL;
    }
    if (mf_mcp_client_initialize(fresh, out_err, err_cap) != 0) {
        mf_mcp_client_free(fresh);
        return NULL;
    }

    pthread_mutex_lock(&s_http_pool_lock);
    int slot = -1;
    int lru = -1;
    int64_t lru_ts = 0;
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (!s_http_pool[i].used) {
            slot = i;
            break;
        }
        if (!s_http_pool[i].in_use && (lru < 0 || s_http_pool[i].last_used < lru_ts)) {
            lru = i;
            lru_ts = s_http_pool[i].last_used;
        }
    }
    if (slot < 0 && lru >= 0) {
        mf_mcp_client_free(s_http_pool[lru].client);
        memset(&s_http_pool[lru], 0, sizeof(s_http_pool[lru]));
        slot = lru;
    }
    if (slot >= 0) {
        s_http_pool[slot].used = true;
        s_http_pool[slot].in_use = true;
        snprintf(s_http_pool[slot].key, sizeof(s_http_pool[slot].key), "%s", key);
        s_http_pool[slot].last_used = now;
        s_http_pool[slot].client = fresh;
    }
    pthread_mutex_unlock(&s_http_pool_lock);
    return fresh;
}

static void
http_pool_release(mf_mcp_client_t* client, bool discard)
{
    if (!client) {
        return;
    }
    bool found = false;
    pthread_mutex_lock(&s_http_pool_lock);
    for (int i = 0; i < LOCAL_MCP_HTTP_POOL_MAX; i++) {
        if (s_http_pool[i].used && s_http_pool[i].client == client) {
            found = true;
            if (discard || s_http_pool[i].key[0] == '\0') {
                mf_mcp_client_free(client);
                memset(&s_http_pool[i], 0, sizeof(s_http_pool[i]));
            } else {
                s_http_pool[i].in_use = false;
                s_http_pool[i].last_used = (int64_t)time(NULL);
            }
            break;
        }
    }
    pthread_mutex_unlock(&s_http_pool_lock);
    if (!found) {
        mf_mcp_client_free(client);
    }
}

void
coding_local_mcp_invalidate_cache(void)
{
    pthread_mutex_lock(&s_cache_lock);
    coding_local_mcp_free_tools(s_cache.tools, s_cache.count);
    free(s_cache.entries);
    memset(&s_cache, 0, sizeof(s_cache));
    pthread_mutex_unlock(&s_cache_lock);
    (void)mf_mcp_stdio_pool_shutdown();
    http_pool_shutdown();
}

size_t
coding_local_mcp_list_server_tools(const char* workspace_root,
                                   const char* server_name,
                                   char        out_names[][128],
                                   size_t      max_items)
{
    if (!server_name || !server_name[0] || !out_names || max_items == 0) {
        return 0;
    }
    size_t           tcnt = 0;
    csilk_ai_tool_t* tools = coding_local_mcp_build_tools(workspace_root, &tcnt);
    coding_local_mcp_free_tools(tools, tcnt);

    const char* ws_key = workspace_root ? workspace_root : "";
    size_t      matched = 0;
    pthread_mutex_lock(&s_cache_lock);
    if (s_cache.valid && s_cache.entries && strcmp(s_cache.workspace_root, ws_key) == 0) {
        for (size_t i = 0; i < s_cache.count && matched < max_items; i++) {
            if (strcmp(s_cache.entries[i].server_name, server_name) == 0 &&
                s_cache.entries[i].tool_name[0]) {
                snprintf(out_names[matched++], 128, "%s", s_cache.entries[i].tool_name);
            }
        }
    }
    pthread_mutex_unlock(&s_cache_lock);
    return matched;
}

csilk_ai_tool_t*
coding_local_mcp_build_tools(const char* workspace_root, size_t* out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    local_mcp_cfg_t cfg;
    load_all_servers(workspace_root, &cfg);
    if (cfg.count == 0) {
        return NULL;
    }

    const char* ws_key = workspace_root ? workspace_root : "";
    pthread_mutex_lock(&s_cache_lock);
    if (s_cache.valid && strcmp(s_cache.workspace_root, ws_key) == 0 &&
        strcmp(s_cache.fingerprint, cfg.fingerprint) == 0) {
        csilk_ai_tool_t* cloned = clone_tools_array(s_cache.tools, s_cache.count);
        if (out_count) {
            *out_count = cloned ? s_cache.count : 0;
        }
        pthread_mutex_unlock(&s_cache_lock);
        return cloned;
    }
    pthread_mutex_unlock(&s_cache_lock);

    csilk_ai_tool_t*        built = NULL;
    local_mcp_tool_entry_t* entries = NULL;
    size_t                  total = 0;

    for (size_t i = 0; i < cfg.count; i++) {
        const mf_mcp_server_t* srv = &cfg.servers[i];
        if (!srv->enabled) {
            continue;
        }
        bool             use_pool =
            (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());
        mf_mcp_client_t* client = NULL;
        char             ierr[256] = {0};
        if (use_pool) {
            int64_t sid = local_mcp_pool_server_id(srv);
            client = mf_mcp_stdio_pool_acquire(1, sid, srv, ierr, sizeof(ierr));
            if (!client) {
                continue;
            }
        } else {
            client = mf_mcp_client_new(srv);
            if (!client) {
                continue;
            }
            if (mf_mcp_client_initialize(client, ierr, sizeof(ierr)) != 0) {
                mf_mcp_client_free(client);
                continue;
            }
        }
        mf_mcp_server_tool_t* tools = NULL;
        size_t                tcnt = 0;
        if (mf_mcp_client_list_tools(client, srv->id, 1, &tools, &tcnt) != 0 || !tools) {
            if (use_pool) {
                mf_mcp_stdio_pool_discard(client);
            } else {
                mf_mcp_client_free(client);
            }
            continue;
        }
        csilk_ai_tool_t* nb =
            (csilk_ai_tool_t*)realloc(built, (total + tcnt) * sizeof(csilk_ai_tool_t));
        if (nb) {
            built = nb;
            local_mcp_tool_entry_t* ne = (local_mcp_tool_entry_t*)realloc(
                entries, (total + tcnt) * sizeof(local_mcp_tool_entry_t));
            if (ne) {
                entries = ne;
                for (size_t j = 0; j < tcnt; j++) {
                    if (!local_mcp_tool_is_allowed(&cfg.filters[i], tools[j].tool_name)) {
                        continue;
                    }
                    char llm_name[LOCAL_MCP_LLM_TOOL_NAME_MAX + 1];
                    local_mcp_format_llm_name(
                        srv->name, tools[j].tool_name, false, 0, llm_name, sizeof(llm_name));
                    for (unsigned seq = 0; seq < 1024; seq++) {
                        bool dup = false;
                        for (size_t k = 0; k < total; k++) {
                            if (strcmp(entries[k].llm_name, llm_name) == 0) {
                                dup = true;
                                break;
                            }
                        }
                        if (!dup) {
                            break;
                        }
                        local_mcp_format_llm_name(
                            srv->name, tools[j].tool_name, true, seq, llm_name, sizeof(llm_name));
                    }
                    csilk_json_t* schema = tools[j].input_schema[0]
                                               ? csilk_json_parse(tools[j].input_schema)
                                               : NULL;
                    if (!schema) {
                        schema = csilk_json_object();
                    }
                    snprintf(entries[total].llm_name, sizeof(entries[total].llm_name), "%s", llm_name);
                    snprintf(entries[total].server_name,
                             sizeof(entries[total].server_name),
                             "%s",
                             srv->name);
                    snprintf(entries[total].tool_name,
                             sizeof(entries[total].tool_name),
                             "%s",
                             tools[j].tool_name);
                    built[total++] = (csilk_ai_tool_t){
                        .type = "function",
                        .function =
                            {
                                .name = strdup(llm_name),
                                .description = strdup(tools[j].description[0]
                                                          ? tools[j].description
                                                          : "(local MCP tool)"),
                                .parameters_json = schema,
                            },
                    };
                }
            }
        }
        free(tools);
        if (use_pool) {
            mf_mcp_stdio_pool_release(client);
        } else {
            mf_mcp_client_free(client);
        }
    }

    pthread_mutex_lock(&s_cache_lock);
    coding_local_mcp_free_tools(s_cache.tools, s_cache.count);
    free(s_cache.entries);
    s_cache.tools = built;
    s_cache.entries = entries;
    s_cache.count = total;
    s_cache.valid = true;
    snprintf(s_cache.workspace_root, sizeof(s_cache.workspace_root), "%s", ws_key);
    snprintf(s_cache.fingerprint, sizeof(s_cache.fingerprint), "%s", cfg.fingerprint);
    csilk_ai_tool_t* out = clone_tools_array(s_cache.tools, s_cache.count);
    if (out_count) {
        *out_count = out ? s_cache.count : 0;
    }
    pthread_mutex_unlock(&s_cache_lock);
    return out;
}

char*
coding_local_mcp_dispatch_cancel(const char*          workspace_root,
                                 const char*          qualified_name,
                                 const csilk_json_t*  args,
                                 const volatile bool* cancel_token)
{
    if (!qualified_name) {
        return strdup("{\"error\":\"malformed local MCP tool name\"}");
    }
    bool is_new_fmt = (strncmp(qualified_name, "mcp_local__", 11) == 0);
    bool is_legacy_fmt = (strncmp(qualified_name, "mcp_local:", 10) == 0);
    if (!is_new_fmt && !is_legacy_fmt) {
        return strdup("{\"error\":\"malformed local MCP tool name\"}");
    }

    local_mcp_cfg_t cfg;
    load_all_servers(workspace_root, &cfg);

    char server_name[128] = {0};
    char tool_name[128] = {0};

    if (is_legacy_fmt) {
        const char* rest = qualified_name + 10;
        const char* sep = strchr(rest, ':');
        if (!sep || sep == rest || !sep[1]) {
            return strdup(
                "{\"error\":\"malformed local MCP tool name (expected mcp_local:<server>:<tool>)\"}");
        }
        size_t slen = (size_t)(sep - rest);
        if (slen >= sizeof(server_name)) {
            return strdup("{\"error\":\"local MCP server name too long\"}");
        }
        memcpy(server_name, rest, slen);
        server_name[slen] = '\0';
        snprintf(tool_name, sizeof(tool_name), "%s", sep + 1);
    } else {
        const char* ws_key = workspace_root ? workspace_root : "";
        bool        resolved = false;
        bool        cache_fresh = false;

        pthread_mutex_lock(&s_cache_lock);
        if (s_cache.valid && s_cache.entries && strcmp(s_cache.workspace_root, ws_key) == 0 &&
            strcmp(s_cache.fingerprint, cfg.fingerprint) == 0) {
            cache_fresh = true;
            for (size_t i = 0; i < s_cache.count; i++) {
                if (strcmp(s_cache.entries[i].llm_name, qualified_name) == 0) {
                    snprintf(server_name, sizeof(server_name), "%s", s_cache.entries[i].server_name);
                    snprintf(tool_name, sizeof(tool_name), "%s", s_cache.entries[i].tool_name);
                    resolved = true;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&s_cache_lock);

        const char* rest = qualified_name + 11;
        size_t      best_srv_idx = SIZE_MAX;
        size_t      best_slen = 0;
        const char* candidate_tool = NULL;
        if (!resolved) {
            for (size_t i = 0; i < cfg.count; i++) {
                char s_san[128];
                local_mcp_sanitize_segment(cfg.servers[i].name, s_san, sizeof(s_san), "server");
                size_t slen = strlen(s_san);
                if (slen > best_slen && strncmp(rest, s_san, slen) == 0 && rest[slen] == '_' &&
                    rest[slen + 1] == '_' && rest[slen + 2] != '\0') {
                    best_slen = slen;
                    best_srv_idx = i;
                    candidate_tool = rest + slen + 2;
                }
            }
        }

        if (!resolved && !cache_fresh &&
            (best_srv_idx == SIZE_MAX || strlen(qualified_name) == LOCAL_MCP_LLM_TOOL_NAME_MAX)) {
            size_t           tmp_cnt = 0;
            csilk_ai_tool_t* tmp_tools = coding_local_mcp_build_tools(workspace_root, &tmp_cnt);
            coding_local_mcp_free_tools(tmp_tools, tmp_cnt);

            pthread_mutex_lock(&s_cache_lock);
            if (s_cache.valid && s_cache.entries && strcmp(s_cache.workspace_root, ws_key) == 0) {
                for (size_t i = 0; i < s_cache.count; i++) {
                    if (strcmp(s_cache.entries[i].llm_name, qualified_name) == 0) {
                        snprintf(
                            server_name, sizeof(server_name), "%s", s_cache.entries[i].server_name);
                        snprintf(tool_name, sizeof(tool_name), "%s", s_cache.entries[i].tool_name);
                        resolved = true;
                        break;
                    }
                }
            }
            pthread_mutex_unlock(&s_cache_lock);
        }

        if (!resolved) {
            if (best_srv_idx != SIZE_MAX && candidate_tool) {
                snprintf(server_name, sizeof(server_name), "%s", cfg.servers[best_srv_idx].name);
                snprintf(tool_name, sizeof(tool_name), "%s", candidate_tool);
            } else {
                const char* sep = strstr(rest, "__");
                if (!sep || sep == rest || !sep[2]) {
                    return strdup(
                        "{\"error\":\"malformed local MCP tool name (expected mcp_local__<server>__<tool>)\"}");
                }
                size_t slen = (size_t)(sep - rest);
                if (slen >= sizeof(server_name)) {
                    return strdup("{\"error\":\"local MCP server name too long\"}");
                }
                memcpy(server_name, rest, slen);
                server_name[slen] = '\0';
                snprintf(tool_name, sizeof(tool_name), "%s", sep + 2);
            }
        }
    }

    const mf_mcp_server_t* srv = find_server_by_name(&cfg, server_name);
    if (!srv || !srv->enabled) {
        return strdup("{\"error\":\"local MCP server not found or disabled\"}");
    }
    size_t srv_idx = (size_t)(srv - cfg.servers);
    if (!local_mcp_tool_is_allowed(&cfg.filters[srv_idx], tool_name)) {
        return strdup("{\"error\":\"local MCP tool disabled by server policy\"}");
    }

    char* args_json = args ? csilk_json_serialize(args, NULL) : strdup("{}");
    char  err_buf[512] = {0};
    char* res = NULL;
    bool  use_pool =
        (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());

    if (use_pool) {
        int64_t sid = local_mcp_pool_server_id(srv);
        for (int attempt = 0; attempt < 2 && !res; attempt++) {
            err_buf[0] = '\0';
            mf_mcp_client_t* client = mf_mcp_stdio_pool_acquire(1, sid, srv, err_buf, sizeof(err_buf));
            if (!client) {
                break;
            }
            mf_mcp_client_set_cancel_token(client, cancel_token);
            res = mf_mcp_client_call_tool(
                client, tool_name, args_json ? args_json : "{}", err_buf, sizeof(err_buf));
            mf_mcp_client_set_cancel_token(client, NULL);
            if (res) {
                mf_mcp_stdio_pool_release(client);
            } else {
                mf_mcp_stdio_pool_discard(client);
            }
        }
        free(args_json);
    } else if (srv->transport == MCP_TRANSPORT_HTTP && coding_local_mcp_is_pool_enabled()) {
        for (int attempt = 0; attempt < 2 && !res; attempt++) {
            err_buf[0] = '\0';
            mf_mcp_client_t* client = http_pool_acquire(srv, err_buf, sizeof(err_buf));
            if (!client) {
                break;
            }
            mf_mcp_client_set_cancel_token(client, cancel_token);
            res = mf_mcp_client_call_tool(
                client, tool_name, args_json ? args_json : "{}", err_buf, sizeof(err_buf));
            mf_mcp_client_set_cancel_token(client, NULL);
            http_pool_release(client, res == NULL);
        }
        free(args_json);
    } else {
        mf_mcp_client_t* client = mf_mcp_client_new(srv);
        if (!client) {
            free(args_json);
            return strdup("{\"error\":\"failed to allocate local MCP client\"}");
        }
        mf_mcp_client_set_cancel_token(client, cancel_token);
        if (mf_mcp_client_initialize(client, err_buf, sizeof(err_buf)) != 0) {
            csilk_json_t* eo = csilk_json_object();
            csilk_json_add_string(eo, "error", err_buf[0] ? err_buf : "MCP initialize failed");
            char* out = csilk_json_serialize(eo, NULL);
            csilk_json_free(eo);
            mf_mcp_client_free(client);
            free(args_json);
            return out ? out : strdup("{\"error\":\"MCP initialize failed\"}");
        }
        res = mf_mcp_client_call_tool(
            client, tool_name, args_json ? args_json : "{}", err_buf, sizeof(err_buf));
        mf_mcp_client_set_cancel_token(client, NULL);
        free(args_json);
        mf_mcp_client_free(client);
    }
    if (!res) {
        csilk_json_t* eo = csilk_json_object();
        csilk_json_add_string(eo, "error", err_buf[0] ? err_buf : "MCP tool call failed");
        char* out = csilk_json_serialize(eo, NULL);
        csilk_json_free(eo);
        return out ? out : strdup("{\"error\":\"MCP tool call failed\"}");
    }
    return res;
}

char*
coding_local_mcp_dispatch(const char*         workspace_root,
                          const char*         qualified_name,
                          const csilk_json_t* args)
{
    return coding_local_mcp_dispatch_cancel(workspace_root, qualified_name, args, NULL);
}

static char*
call_mcp_server_fn(const mf_mcp_server_t* srv,
                   const char*            uri_or_null,
                   char*                  err_buf,
                   size_t                 err_cap)
{
    bool  use_pool = (srv->transport == MCP_TRANSPORT_STDIO && coding_local_mcp_is_pool_enabled());
    char* res = NULL;
    if (use_pool) {
        int64_t sid = local_mcp_pool_server_id(srv);
        for (int attempt = 0; attempt < 2 && !res; attempt++) {
            if (err_buf && err_cap > 0) {
                err_buf[0] = '\0';
            }
            mf_mcp_client_t* client = mf_mcp_stdio_pool_acquire(1, sid, srv, err_buf, err_cap);
            if (!client) {
                break;
            }
            res = uri_or_null
                      ? mf_mcp_client_read_resource(client, uri_or_null, err_buf, err_cap)
                      : mf_mcp_client_list_resources(client, err_buf, err_cap);
            if (res) {
                mf_mcp_stdio_pool_release(client);
            } else {
                mf_mcp_stdio_pool_discard(client);
            }
        }
    } else {
        mf_mcp_client_t* client = mf_mcp_client_new(srv);
        if (!client) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "failed to allocate local MCP client");
            }
            return NULL;
        }
        if (mf_mcp_client_initialize(client, err_buf, err_cap) != 0) {
            mf_mcp_client_free(client);
            return NULL;
        }
        res = uri_or_null ? mf_mcp_client_read_resource(client, uri_or_null, err_buf, err_cap)
                          : mf_mcp_client_list_resources(client, err_buf, err_cap);
        mf_mcp_client_free(client);
    }
    return res;
}

char*
coding_local_mcp_list_resources(const char* workspace_root,
                                const char* server_filter,
                                char*       err_buf,
                                size_t      err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    local_mcp_cfg_t cfg;
    load_all_servers(workspace_root, &cfg);
    csilk_json_t* all = csilk_json_array();
    bool          found_filter = false;
    bool          has_filter = (server_filter && server_filter[0]);

    for (size_t i = 0; i < cfg.count; i++) {
        const mf_mcp_server_t* srv = &cfg.servers[i];
        if (!srv->enabled) {
            continue;
        }
        if (has_filter && strcmp(srv->name, server_filter) != 0) {
            continue;
        }
        found_filter = true;
        char  serr[256] = {0};
        char* raw = call_mcp_server_fn(srv, NULL, serr, sizeof(serr));
        if (!raw) {
            if (has_filter) {
                csilk_json_free(all);
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "%s", serr[0] ? serr : "resources/list failed");
                }
                return NULL;
            }
            continue;
        }
        csilk_json_t* parsed = csilk_json_parse(raw);
        free(raw);
        const csilk_json_t* rarr = parsed ? csilk_json_get_array(parsed, "resources") : NULL;
        if (rarr && csilk_json_is_array(rarr)) {
            size_t rn = csilk_json_array_size(rarr);
            for (size_t ri = 0; ri < rn; ri++) {
                const csilk_json_t* it = csilk_json_array_get(rarr, ri);
                csilk_json_t*       cp = it ? csilk_json_copy(it) : NULL;
                if (cp && csilk_json_is_object(cp)) {
                    csilk_json_add_string(cp, "server", srv->name);
                    csilk_json_array_append(all, cp);
                } else {
                    csilk_json_free(cp);
                }
            }
        }
        csilk_json_free(parsed);
    }

    if (has_filter && !found_filter) {
        csilk_json_free(all);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found or disabled", server_filter);
        }
        return NULL;
    }

    csilk_json_t* out = csilk_json_object();
    csilk_json_add_bool(out, "ok", true);
    csilk_json_add_array(out, "resources", all);
    char* s = csilk_json_serialize(out, NULL);
    csilk_json_free(out);
    return s;
}

char*
coding_local_mcp_read_resource(const char* workspace_root,
                               const char* server_name,
                               const char* uri,
                               char*       err_buf,
                               size_t      err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!server_name || !server_name[0] || !uri || !uri[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server and uri are required");
        }
        return NULL;
    }
    local_mcp_cfg_t cfg;
    load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* srv = find_server_by_name(&cfg, server_name);
    if (!srv || !srv->enabled) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "MCP server '%s' not found or disabled", server_name);
        }
        return NULL;
    }
    char* raw = call_mcp_server_fn(srv, uri, err_buf, err_cap);
    if (!raw) {
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    csilk_json_t* out = csilk_json_object();
    csilk_json_add_bool(out, "ok", true);
    csilk_json_add_string(out, "server", server_name);
    csilk_json_add_string(out, "uri", uri);
    if (parsed) {
        csilk_json_add_object(out, "result", parsed);
    } else {
        csilk_json_add_string(out, "result", raw);
    }
    free(raw);
    char* s = csilk_json_serialize(out, NULL);
    csilk_json_free(out);
    return s;
}
