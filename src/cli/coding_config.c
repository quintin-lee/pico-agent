#include "cli/coding_config.h"

#include "csilk/csilk.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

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

static ai_exec_rule_action_t
parse_rule_action(const char* s)
{
    if (!s) {
        return AI_EXEC_RULE_NONE;
    }
    if (strcasecmp(s, "allow") == 0) {
        return AI_EXEC_RULE_ALLOW;
    }
    if (strcasecmp(s, "prompt") == 0) {
        return AI_EXEC_RULE_PROMPT;
    }
    if (strcasecmp(s, "forbid") == 0 || strcasecmp(s, "deny") == 0) {
        return AI_EXEC_RULE_FORBID;
    }
    return AI_EXEC_RULE_NONE;
}

static void
add_extra_dir_unique(pico_coding_config_t* cfg, const char* dir)
{
    if (!cfg || !dir || !dir[0] || cfg->extra_writable_dir_count >= AI_MAX_EXTRA_WRITABLE_DIRS) {
        return;
    }
    for (size_t i = 0; i < cfg->extra_writable_dir_count; i++) {
        if (strcmp(cfg->extra_writable_dirs[i], dir) == 0) {
            return;
        }
    }
    snprintf(cfg->extra_writable_dirs[cfg->extra_writable_dir_count++],
             PATH_MAX,
             "%s",
             dir);
}

static void
add_or_replace_rule(pico_coding_config_t* cfg, const char* prefix, ai_exec_rule_action_t action)
{
    if (!cfg || !prefix || !prefix[0] || action == AI_EXEC_RULE_NONE) {
        return;
    }
    for (size_t i = 0; i < cfg->exec_rule_count; i++) {
        if (strcmp(cfg->exec_rules[i].prefix, prefix) == 0) {
            cfg->exec_rules[i].action = action;
            return;
        }
    }
    if (cfg->exec_rule_count < AI_MAX_EXEC_POLICY_RULES) {
        snprintf(cfg->exec_rules[cfg->exec_rule_count].prefix,
                 sizeof(cfg->exec_rules[0].prefix),
                 "%s",
                 prefix);
        cfg->exec_rules[cfg->exec_rule_count].action = action;
        cfg->exec_rule_count++;
    }
}

static void
apply_json_layer(const csilk_json_t* obj, pico_coding_config_t* cfg)
{
    if (!obj || !csilk_json_is_object(obj) || !cfg) {
        return;
    }
    const char* s = csilk_json_get_string(obj, "provider");
    if (s && s[0]) {
        snprintf(cfg->provider, sizeof(cfg->provider), "%s", s);
    }
    s = csilk_json_get_string(obj, "model");
    if (s && s[0]) {
        snprintf(cfg->model, sizeof(cfg->model), "%s", s);
    }
    s = csilk_json_get_string(obj, "reasoning_effort");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "effort");
    }
    if (s && s[0]) {
        snprintf(cfg->reasoning_effort, sizeof(cfg->reasoning_effort), "%s", s);
    }
    s = csilk_json_get_string(obj, "sandbox_mode");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "sandbox");
    }
    if (s && s[0]) {
        cfg->has_sandbox = true;
        cfg->sandbox = ai_sandbox_mode_from_string(s);
    }
    s = csilk_json_get_string(obj, "approval_policy");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "approval");
    }
    if (s && s[0]) {
        cfg->has_approval = true;
        cfg->approval = ai_approval_policy_from_string(s);
    }
    const csilk_json_t* mt = csilk_json_get(obj, "max_turns");
    if (mt && csilk_json_is_number(mt)) {
        int v = (int)csilk_json_as_int64(mt, 0);
        if (v > 0 && v <= 200) {
            cfg->max_turns = v;
        }
    }
    const csilk_json_t* cw = csilk_json_get(obj, "context_window");
    if (cw && csilk_json_is_number(cw)) {
        int v = (int)csilk_json_as_int64(cw, 0);
        if (v >= 4096) {
            cfg->context_window = v;
        }
    }
    const csilk_json_t* th = csilk_json_get(obj, "enable_thinking");
    if (!th) {
        th = csilk_json_get(obj, "thinking");
    }
    if (th && csilk_json_is_bool(th)) {
        cfg->has_thinking = true;
        cfg->enable_thinking = csilk_json_bool_value(th);
    }
    const csilk_json_t* ws = csilk_json_get(obj, "web_search");
    if (ws && csilk_json_is_bool(ws)) {
        cfg->has_web_search = true;
        cfg->web_search = csilk_json_bool_value(ws);
    }
    const csilk_json_t* acp = csilk_json_get(obj, "auto_compact_pct");
    if (acp && csilk_json_is_number(acp)) {
        int v = (int)csilk_json_as_int64(acp, 0);
        if (v == 0) {
            cfg->auto_compact_pct = -1;
        } else if (v >= 40 && v <= 95) {
            cfg->auto_compact_pct = v;
        }
    }
    const csilk_json_t* bell_n = csilk_json_get(obj, "bell");
    if (bell_n && csilk_json_is_bool(bell_n)) {
        cfg->has_bell = true;
        cfg->bell = csilk_json_bool_value(bell_n);
    }
    const csilk_json_t* notify_n = csilk_json_get(obj, "notify");
    if (notify_n) {
        if (csilk_json_is_string(notify_n)) {
            const char* ns = csilk_json_string_value(notify_n);
            if (ns) {
                snprintf(cfg->notify_cmd, sizeof(cfg->notify_cmd), "%s", ns);
            }
        } else if (csilk_json_is_array(notify_n)) {
            size_t n = csilk_json_array_size(notify_n);
            size_t pos = 0;
            cfg->notify_cmd[0] = '\0';
            for (size_t i = 0; i < n && pos + 4 < sizeof(cfg->notify_cmd); i++) {
                const csilk_json_t* it = csilk_json_array_get(notify_n, i);
                const char*         part = csilk_json_string_value(it);
                if (!part) {
                    continue;
                }
                if (pos > 0) {
                    cfg->notify_cmd[pos++] = ' ';
                }
                if (pos + 2 >= sizeof(cfg->notify_cmd)) {
                    break;
                }
                cfg->notify_cmd[pos++] = '\'';
                for (const char* p = part; *p && pos + 5 < sizeof(cfg->notify_cmd); p++) {
                    if (*p == '\'') {
                        memcpy(cfg->notify_cmd + pos, "'\\''", 4);
                        pos += 4;
                    } else {
                        cfg->notify_cmd[pos++] = *p;
                    }
                }
                cfg->notify_cmd[pos++] = '\'';
                cfg->notify_cmd[pos] = '\0';
            }
        }
    }
    const csilk_json_t* envp = csilk_json_get_object(obj, "shell_environment_policy");
    if (envp && csilk_json_is_object(envp)) {
        cfg->has_env_policy = true;
        const char* inh = csilk_json_get_string(envp, "inherit");
        if (inh && inh[0]) {
            cfg->env_policy.mode = ai_env_policy_mode_from_string(inh);
        }
        const csilk_json_t* excl = csilk_json_get_array(envp, "exclude");
        if (excl && csilk_json_is_array(excl)) {
            size_t n = csilk_json_array_size(excl);
            for (size_t i = 0; i < n && cfg->env_policy.exclude_count < AI_MAX_ENV_RULES; i++) {
                const char* pat = csilk_json_string_value(csilk_json_array_get(excl, i));
                if (pat && pat[0]) {
                    snprintf(cfg->env_policy.exclude[cfg->env_policy.exclude_count++], 64, "%s", pat);
                }
            }
        }
        const csilk_json_t* incl = csilk_json_get_array(envp, "include");
        if (incl && csilk_json_is_array(incl)) {
            size_t n = csilk_json_array_size(incl);
            for (size_t i = 0; i < n && cfg->env_policy.include_count < AI_MAX_ENV_RULES; i++) {
                const char* pat = csilk_json_string_value(csilk_json_array_get(incl, i));
                if (pat && pat[0]) {
                    snprintf(cfg->env_policy.include[cfg->env_policy.include_count++], 64, "%s", pat);
                }
            }
        }
        const csilk_json_t* set_obj = csilk_json_get_object(envp, "set");
        if (set_obj && csilk_json_is_object(set_obj)) {
            size_t n = csilk_json_object_size(set_obj);
            for (size_t i = 0; i < n; i++) {
                const char*         k = csilk_json_object_key(set_obj, i);
                const csilk_json_t* v = csilk_json_object_val(set_obj, i);
                const char*         vs = v ? csilk_json_string_value(v) : NULL;
                if (!k || !k[0] || !vs) {
                    continue;
                }
                size_t slot = cfg->env_policy.set_count;
                for (size_t j = 0; j < cfg->env_policy.set_count; j++) {
                    if (strcmp(cfg->env_policy.set_keys[j], k) == 0) {
                        slot = j;
                        break;
                    }
                }
                if (slot < AI_MAX_ENV_RULES) {
                    snprintf(cfg->env_policy.set_keys[slot], 64, "%s", k);
                    snprintf(cfg->env_policy.set_vals[slot], 256, "%s", vs);
                    if (slot == cfg->env_policy.set_count) {
                        cfg->env_policy.set_count++;
                    }
                }
            }
        }
    }
    s = csilk_json_get_string(obj, "profile");
    if (s && s[0]) {
        snprintf(cfg->profile, sizeof(cfg->profile), "%s", s);
    }

    const csilk_json_t* add_dirs = csilk_json_get_array(obj, "add_dirs");
    if (add_dirs && csilk_json_is_array(add_dirs)) {
        size_t n = csilk_json_array_size(add_dirs);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(add_dirs, i);
            const char*         ds = csilk_json_string_value(it);
            if (ds && ds[0]) {
                add_extra_dir_unique(cfg, ds);
            }
        }
    }

    const csilk_json_t* rules = csilk_json_get_array(obj, "exec_policy");
    if (rules && csilk_json_is_array(rules)) {
        size_t n = csilk_json_array_size(rules);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(rules, i);
            if (!it || !csilk_json_is_object(it)) {
                continue;
            }
            const char* pfx = csilk_json_get_string(it, "prefix");
            const char* act = csilk_json_get_string(it, "action");
            add_or_replace_rule(cfg, pfx, parse_rule_action(act));
        }
    }
}

void
pico_coding_config_load(const char*           workspace_root,
                        const char*           profile_override,
                        pico_coding_config_t* out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));

    csilk_json_t* user_doc = NULL;
    csilk_json_t* ws_doc = NULL;

    char pico_home[PATH_MAX];
    if (get_pico_home(pico_home, sizeof(pico_home))) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/config.json", pico_home) < (int)sizeof(path)) {
            user_doc = read_json_file(path);
        }
    }
    if (workspace_root && workspace_root[0]) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/.pico-agent/config.json", workspace_root) <
            (int)sizeof(path)) {
            ws_doc = read_json_file(path);
        }
    }

    if (user_doc) {
        apply_json_layer(user_doc, out);
    }
    if (ws_doc) {
        apply_json_layer(ws_doc, out);
    }

    const char* active_profile =
        (profile_override && profile_override[0]) ? profile_override : out->profile;
    if (active_profile && active_profile[0]) {
        snprintf(out->profile, sizeof(out->profile), "%s", active_profile);
        if (user_doc) {
            const csilk_json_t* profiles = csilk_json_get_object(user_doc, "profiles");
            const csilk_json_t* prof =
                profiles ? csilk_json_get_object(profiles, active_profile) : NULL;
            if (prof) {
                apply_json_layer(prof, out);
            }
        }
        if (ws_doc) {
            const csilk_json_t* profiles = csilk_json_get_object(ws_doc, "profiles");
            const csilk_json_t* prof =
                profiles ? csilk_json_get_object(profiles, active_profile) : NULL;
            if (prof) {
                apply_json_layer(prof, out);
            }
        }
    }

    csilk_json_free(user_doc);
    csilk_json_free(ws_doc);
}

int
pico_coding_config_apply_override(pico_coding_config_t* cfg, const char* kv)
{
    if (!cfg || !kv || !kv[0]) {
        return -1;
    }
    const char* eq = strchr(kv, '=');
    if (!eq || eq == kv) {
        return -1;
    }
    size_t klen = (size_t)(eq - kv);
    if (klen >= 64) {
        return -1;
    }
    char key[64];
    memcpy(key, kv, klen);
    key[klen] = '\0';
    const char* val = eq + 1;

    if (strcmp(key, "model") == 0) {
        snprintf(cfg->model, sizeof(cfg->model), "%s", val);
        return 0;
    }
    if (strcmp(key, "provider") == 0) {
        snprintf(cfg->provider, sizeof(cfg->provider), "%s", val);
        return 0;
    }
    if (strcmp(key, "reasoning_effort") == 0 || strcmp(key, "effort") == 0) {
        if (strcmp(val, "auto") != 0 && strcmp(val, "low") != 0 &&
            strcmp(val, "medium") != 0 && strcmp(val, "high") != 0) {
            return -1;
        }
        snprintf(cfg->reasoning_effort, sizeof(cfg->reasoning_effort), "%s", val);
        return 0;
    }
    if (strcmp(key, "sandbox") == 0 || strcmp(key, "sandbox_mode") == 0) {
        cfg->has_sandbox = true;
        cfg->sandbox = ai_sandbox_mode_from_string(val);
        return 0;
    }
    if (strcmp(key, "approval") == 0 || strcmp(key, "approval_policy") == 0) {
        cfg->has_approval = true;
        cfg->approval = ai_approval_policy_from_string(val);
        return 0;
    }
    if (strcmp(key, "max_turns") == 0) {
        int v = atoi(val);
        if (v <= 0 || v > 200) {
            return -1;
        }
        cfg->max_turns = v;
        return 0;
    }
    if (strcmp(key, "context_window") == 0) {
        int v = atoi(val);
        if (v < 4096) {
            return -1;
        }
        cfg->context_window = v;
        return 0;
    }
    if (strcmp(key, "thinking") == 0 || strcmp(key, "enable_thinking") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "add_dir") == 0) {
        if (!val[0]) {
            return -1;
        }
        add_extra_dir_unique(cfg, val);
        return 0;
    }
    if (strcmp(key, "web_search") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "auto_compact_pct") == 0) {
        int v = atoi(val);
        if (v == 0) {
            cfg->auto_compact_pct = -1;
            return 0;
        }
        if (v < 40 || v > 95) {
            return -1;
        }
        cfg->auto_compact_pct = v;
        return 0;
    }
    if (strcmp(key, "bell") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_bell = true;
            cfg->bell = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_bell = true;
            cfg->bell = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "notify") == 0) {
        snprintf(cfg->notify_cmd, sizeof(cfg->notify_cmd), "%s", val);
        return 0;
    }
    if (strcmp(key, "env_policy") == 0 || strcmp(key, "shell_environment_policy") == 0) {
        if (strcasecmp(val, "core") != 0 && strcasecmp(val, "all") != 0 &&
            strcasecmp(val, "none") != 0 && strcasecmp(val, "minimal") != 0) {
            return -1;
        }
        cfg->has_env_policy = true;
        cfg->env_policy.mode = ai_env_policy_mode_from_string(val);
        return 0;
    }
    return -1;
}
