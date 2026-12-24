#include "cli/config/coding_config.h"
#include "services/ai/coding/mcp/coding_local_mcp_priv.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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
merge_servers_object(const csilk_json_t* map, coding_lmcp_cfg_t* cfg)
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

        {
            const csilk_json_t* lazy_n = csilk_json_get(entry, "lazy_startup");
            const char*         sm = csilk_json_get_string(entry, "startup_mode");
            if (lazy_n) {
                cfg->extras[slot].lazy_startup = csilk_json_as_bool(lazy_n, false);
            } else if (sm && strcasecmp(sm, "lazy") == 0) {
                cfg->extras[slot].lazy_startup = true;
            }
            const csilk_json_t* oa = csilk_json_get_object(entry, "oauth");
            if (oa && csilk_json_is_object(oa)) {
                const char* v = csilk_json_get_string(oa, "authorization_url");
                if (v && v[0]) {
                    snprintf(cfg->extras[slot].oauth_authorization_url,
                             sizeof(cfg->extras[slot].oauth_authorization_url),
                             "%s",
                             v);
                }
                v = csilk_json_get_string(oa, "token_url");
                if (v && v[0]) {
                    snprintf(cfg->extras[slot].oauth_token_url,
                             sizeof(cfg->extras[slot].oauth_token_url),
                             "%s",
                             v);
                }
                v = csilk_json_get_string(oa, "client_id");
                if (v && v[0]) {
                    snprintf(cfg->extras[slot].oauth_client_id,
                             sizeof(cfg->extras[slot].oauth_client_id),
                             "%s",
                             v);
                }
                v = csilk_json_get_string(oa, "client_secret");
                if (v && v[0]) {
                    char buf[256];
                    expand_env_refs(v, buf, sizeof(buf));
                    snprintf(cfg->extras[slot].oauth_client_secret,
                             sizeof(cfg->extras[slot].oauth_client_secret),
                             "%s",
                             buf);
                }
                v = csilk_json_get_string(oa, "scopes");
                if (v && v[0]) {
                    snprintf(cfg->extras[slot].oauth_scopes,
                             sizeof(cfg->extras[slot].oauth_scopes),
                             "%s",
                             v);
                }
            }
        }

        if (slot == cfg->count) {
            cfg->count++;
        }
    }
}

static void
load_mcp_from_file(const char* path, bool is_config_json, coding_lmcp_cfg_t* cfg)
{
    append_file_stat_fp(cfg->fingerprint, sizeof(cfg->fingerprint), path);
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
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
load_mcp_from_toml(const char* path, coding_lmcp_cfg_t* cfg)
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

void
coding_lmcp_load_all_servers(const char* workspace_root, coding_lmcp_cfg_t* cfg)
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
    if (coding_lmcp_get_pico_home(pico_home, sizeof(pico_home))) {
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
