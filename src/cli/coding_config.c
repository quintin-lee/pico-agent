#include "cli/coding_config.h"
#include "services/ai/coding/coding_sandbox.h"

#include "csilk/csilk.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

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
add_or_replace_rule(pico_coding_config_t* cfg,
                    const char*           prefix,
                    ai_exec_rule_action_t action,
                    const char*           justification)
{
    if (!cfg || !prefix || !prefix[0] || action == AI_EXEC_RULE_NONE) {
        return;
    }
    for (size_t i = 0; i < cfg->exec_rule_count; i++) {
        if (strcmp(cfg->exec_rules[i].prefix, prefix) == 0) {
            cfg->exec_rules[i].action = action;
            if (justification && justification[0]) {
                snprintf(cfg->exec_rules[i].justification,
                         sizeof(cfg->exec_rules[i].justification),
                         "%s",
                         justification);
            }
            return;
        }
    }
    if (cfg->exec_rule_count < AI_MAX_EXEC_POLICY_RULES) {
        snprintf(cfg->exec_rules[cfg->exec_rule_count].prefix,
                 sizeof(cfg->exec_rules[0].prefix),
                 "%s",
                 prefix);
        cfg->exec_rules[cfg->exec_rule_count].action = action;
        if (justification && justification[0]) {
            snprintf(cfg->exec_rules[cfg->exec_rule_count].justification,
                     sizeof(cfg->exec_rules[0].justification),
                     "%s",
                     justification);
        } else {
            cfg->exec_rules[cfg->exec_rule_count].justification[0] = '\0';
        }
        cfg->exec_rule_count++;
    }
}

static void
load_rules_dir_into_cfg(pico_coding_config_t* cfg,
                        const char*           dir_path,
                        bool                  restricted)
{
    if (!cfg || !dir_path || !dir_path[0]) {
        return;
    }
    ai_exec_policy_rule_t loaded[AI_MAX_EXEC_POLICY_RULES];
    size_t                n = coding_exec_policy_load_rules_dir(dir_path, loaded, AI_MAX_EXEC_POLICY_RULES);
    for (size_t i = 0; i < n; i++) {
        if (restricted && loaded[i].action == AI_EXEC_RULE_ALLOW) {
            cfg->workspace_trust_restricted = true;
            continue;
        }
        add_or_replace_rule(cfg, loaded[i].prefix, loaded[i].action, loaded[i].justification);
    }
}

static int
ensure_dir_recursive_cfg(const char* path)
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
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST) ? 0 : -1;
}

static int
write_json_file_atomic(const char* path, const csilk_json_t* obj)
{
    size_t len = 0;
    char*  s = csilk_json_serialize_pretty(obj, &len);
    if (!s) {
        return -1;
    }
    char tmp[PATH_MAX + 32];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        free(s);
        return -1;
    }
    FILE* fp = fopen(tmp, "wb");
    if (!fp) {
        free(s);
        return -1;
    }
    size_t w = fwrite(s, 1, len, fp);
    int    cr = fclose(fp);
    free(s);
    if (w != len || cr != 0) {
        (void)unlink(tmp);
        return -1;
    }
    if (chmod(tmp, 0600) != 0 || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}

static void
canonicalize_ws(const char* workspace_root, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!workspace_root || !workspace_root[0]) {
        return;
    }
    char resolved[PATH_MAX];
    if (realpath(workspace_root, resolved)) {
        snprintf(out, cap, "%s", resolved);
    } else {
        snprintf(out, cap, "%s", workspace_root);
    }
}

static const char*
action_to_str(ai_exec_rule_action_t action)
{
    switch (action) {
    case AI_EXEC_RULE_ALLOW:
        return "allow";
    case AI_EXEC_RULE_PROMPT:
        return "prompt";
    case AI_EXEC_RULE_FORBID:
        return "forbid";
    default:
        return "prompt";
    }
}

static void
apply_json_layer(const csilk_json_t* obj, pico_coding_config_t* cfg, bool restricted)
{
    if (!obj || !csilk_json_is_object(obj) || !cfg) {
        return;
    }
    const char* s = csilk_json_get_string(obj, "provider");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "model_provider");
    }
    if (s && s[0]) {
        snprintf(cfg->provider, sizeof(cfg->provider), "%s", s);
    }
    s = csilk_json_get_string(obj, "model");
    if (s && s[0]) {
        snprintf(cfg->model, sizeof(cfg->model), "%s", s);
    }
    s = csilk_json_get_string(obj, "reasoning_effort");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "model_reasoning_effort");
    }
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
        ai_sandbox_mode_t next_sb = ai_sandbox_mode_from_string(s);
        if (restricted && next_sb == AI_SANDBOX_DANGER_FULL_ACCESS) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_sandbox = true;
            cfg->sandbox = next_sb;
        }
    }
    s = csilk_json_get_string(obj, "approval_policy");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "approval");
    }
    if (s && s[0]) {
        ai_approval_policy_t next_ap = ai_approval_policy_from_string(s);
        if (restricted && next_ap == AI_APPROVAL_NEVER) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_approval = true;
            cfg->approval = next_ap;
        }
    }
    const csilk_json_t* mt = csilk_json_get(obj, "max_turns");
    if (mt && csilk_json_is_number(mt)) {
        int v = (int)csilk_json_as_int64(mt, 0);
        if (v > 0 && v <= AI_CODING_MAX_TURNS_LIMIT) {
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
    if (ws) {
        if (csilk_json_is_bool(ws)) {
            cfg->has_web_search = true;
            cfg->web_search = csilk_json_bool_value(ws);
            snprintf(cfg->web_search_mode,
                     sizeof(cfg->web_search_mode),
                     "%s",
                     cfg->web_search ? "live" : "disabled");
        } else if (csilk_json_is_string(ws)) {
            const char* wms = csilk_json_string_value(ws);
            if (wms && (strcasecmp(wms, "live") == 0 || strcasecmp(wms, "cached") == 0)) {
                cfg->has_web_search = true;
                cfg->web_search = true;
                snprintf(cfg->web_search_mode,
                         sizeof(cfg->web_search_mode),
                         "%s",
                         strcasecmp(wms, "cached") == 0 ? "cached" : "live");
            } else if (wms && (strcasecmp(wms, "disabled") == 0 || strcasecmp(wms, "off") == 0 ||
                               strcasecmp(wms, "false") == 0)) {
                cfg->has_web_search = true;
                cfg->web_search = false;
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
            }
        }
    }
    const csilk_json_t* tui_obj = csilk_json_get_object(obj, "tui");
    if (tui_obj && csilk_json_is_object(tui_obj)) {
        const csilk_json_t* tv = csilk_json_get(tui_obj, "mouse_scroll");
        if (tv && csilk_json_is_bool(tv)) {
            cfg->tui_mouse_scroll = csilk_json_bool_value(tv);
        }
        tv = csilk_json_get(tui_obj, "bell");
        if (!tv) {
            tv = csilk_json_get(tui_obj, "notifications");
        }
        if (tv && csilk_json_is_bool(tv)) {
            cfg->has_bell = true;
            cfg->bell = csilk_json_bool_value(tv);
        }
        const char* thm = csilk_json_get_string(tui_obj, "theme");
        if (thm && (strcasecmp(thm, "codex") == 0 || strcasecmp(thm, "nord") == 0 ||
                    strcasecmp(thm, "mono") == 0)) {
            snprintf(cfg->tui_theme,
                     sizeof(cfg->tui_theme),
                     "%s",
                     strcasecmp(thm, "nord") == 0 ? "nord"
                                                  : (strcasecmp(thm, "mono") == 0 ? "mono" : "codex"));
        }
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
    const csilk_json_t* tms = csilk_json_get(obj, "tui_mouse_scroll");
    if (tms && csilk_json_is_bool(tms)) {
        cfg->tui_mouse_scroll = csilk_json_bool_value(tms);
    }
    const csilk_json_t* har = csilk_json_get(obj, "hide_agent_reasoning");
    if (har && csilk_json_is_bool(har)) {
        cfg->has_thinking = true;
        cfg->enable_thinking = !csilk_json_bool_value(har);
    }
    s = csilk_json_get_string(obj, "model_verbosity");
    if (s && s[0]) {
        if (strcasecmp(s, "low") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "low");
        } else if (strcasecmp(s, "medium") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "medium");
        } else if (strcasecmp(s, "high") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "high");
        }
    }
    const csilk_json_t* pdmb = csilk_json_get(obj, "project_doc_max_bytes");
    if (pdmb && csilk_json_is_number(pdmb)) {
        int v = (int)csilk_json_as_int64(pdmb, 0);
        if (v >= 4096 && v <= 131072) {
            cfg->project_doc_max_bytes = v;
        }
    }
    const csilk_json_t* pdfb = csilk_json_get_array(obj, "project_doc_fallback_filenames");
    if (pdfb && csilk_json_is_array(pdfb)) {
        size_t n = csilk_json_array_size(pdfb);
        for (size_t i = 0; i < n && cfg->project_doc_fallback_count < AI_MAX_DOC_FALLBACK_NAMES; i++) {
            const char* fn = csilk_json_string_value(csilk_json_array_get(pdfb, i));
            if (!fn || !fn[0] || strlen(fn) >= 64 || strchr(fn, '/') != NULL ||
                strstr(fn, "..") != NULL) {
                continue;
            }
            bool exists = false;
            for (size_t j = 0; j < cfg->project_doc_fallback_count; j++) {
                if (strcmp(cfg->project_doc_fallback_filenames[j], fn) == 0) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                snprintf(cfg->project_doc_fallback_filenames[cfg->project_doc_fallback_count++],
                         64,
                         "%s",
                         fn);
            }
        }
    }
    const csilk_json_t* sna_top = csilk_json_get(obj, "sandbox_network_access");
    if (sna_top && csilk_json_is_bool(sna_top)) {
        bool bv = csilk_json_bool_value(sna_top);
        if (restricted && bv) {
            cfg->workspace_trust_restricted = true;
        } else {
            cfg->has_sandbox_network = true;
            cfg->sandbox_network_access = bv;
        }
    }
    const csilk_json_t* sww = csilk_json_get_object(obj, "sandbox_workspace_write");
    if (sww && csilk_json_is_object(sww)) {
        const csilk_json_t* wr = csilk_json_get_array(sww, "writable_roots");
        if (wr && csilk_json_is_array(wr)) {
            if (restricted) {
                if (csilk_json_array_size(wr) > 0) {
                    cfg->workspace_trust_restricted = true;
                }
            } else {
                size_t n = csilk_json_array_size(wr);
                for (size_t i = 0; i < n; i++) {
                    const char* ds = csilk_json_string_value(csilk_json_array_get(wr, i));
                    if (ds && ds[0]) {
                        add_extra_dir_unique(cfg, ds);
                    }
                }
            }
        }
        const csilk_json_t* na = csilk_json_get(sww, "network_access");
        if (na && csilk_json_is_bool(na)) {
            bool bv = csilk_json_bool_value(na);
            if (restricted && bv) {
                cfg->workspace_trust_restricted = true;
            } else {
                cfg->has_sandbox_network = true;
                cfg->sandbox_network_access = bv;
            }
        }
    }
    const csilk_json_t* hist_obj = csilk_json_get_object(obj, "history");
    const char*         hist_pers = hist_obj ? csilk_json_get_string(hist_obj, "persistence") : NULL;
    if (!hist_pers || !hist_pers[0]) {
        hist_pers = csilk_json_get_string(obj, "history_persistence");
    }
    if (hist_pers && hist_pers[0]) {
        if (strcasecmp(hist_pers, "none") == 0) {
            cfg->history_disabled = true;
        } else if (strcasecmp(hist_pers, "save-all") == 0 ||
                   strcasecmp(hist_pers, "save_all") == 0) {
            cfg->history_disabled = false;
        }
    }
    const csilk_json_t* notify_n = csilk_json_get(obj, "notify");
    if (notify_n && restricted) {
        cfg->workspace_trust_restricted = true;
    } else if (notify_n) {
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
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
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
    }
    s = csilk_json_get_string(obj, "profile");
    if (s && s[0]) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            snprintf(cfg->profile, sizeof(cfg->profile), "%s", s);
        }
    }
    s = csilk_json_get_string(obj, "personality");
    if (s && s[0]) {
        if (strcasecmp(s, "friendly") == 0) {
            snprintf(cfg->personality, sizeof(cfg->personality), "friendly");
        } else if (strcasecmp(s, "terse") == 0) {
            snprintf(cfg->personality, sizeof(cfg->personality), "terse");
        } else {
            snprintf(cfg->personality, sizeof(cfg->personality), "pragmatic");
        }
    }
    s = csilk_json_get_string(obj, "developer_instructions");
    if (s) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            snprintf(cfg->developer_instructions, sizeof(cfg->developer_instructions), "%s", s);
        }
    }
    s = csilk_json_get_string(obj, "model_instructions_file");
    if (s && s[0]) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            snprintf(cfg->model_instructions_file, sizeof(cfg->model_instructions_file), "%s", s);
        }
    }
    const csilk_json_t* hooks_obj = csilk_json_get_object(obj, "hooks");
    if (hooks_obj && csilk_json_is_object(hooks_obj)) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            static const char* const k_ev_snake[7] = {
                "pre_tool_use", "post_tool_use", "stop", "pre_compact", "post_compact",
                "session_start", "user_prompt_submit"};
            static const char* const k_ev_pascal[7] = {
                "PreToolUse", "PostToolUse", "Stop", "PreCompact", "PostCompact",
                "SessionStart", "UserPromptSubmit"};
            for (int e = 0; e < 7; e++) {
                const csilk_json_t* node = csilk_json_get(hooks_obj, k_ev_snake[e]);
                if (!node) {
                    node = csilk_json_get(hooks_obj, k_ev_pascal[e]);
                }
                if (!node) {
                    continue;
                }
                char (*dst)[512] = NULL;
                char (*dst_m)[128] = NULL;
                size_t* dst_cnt = NULL;
                if (e == 0) {
                    dst = cfg->hooks.pre_tool_use;
                    dst_m = cfg->hooks.pre_tool_matchers;
                    dst_cnt = &cfg->hooks.pre_tool_use_count;
                } else if (e == 1) {
                    dst = cfg->hooks.post_tool_use;
                    dst_m = cfg->hooks.post_tool_matchers;
                    dst_cnt = &cfg->hooks.post_tool_use_count;
                } else if (e == 2) {
                    dst = cfg->hooks.stop;
                    dst_cnt = &cfg->hooks.stop_count;
                } else if (e == 3) {
                    dst = cfg->hooks.pre_compact;
                    dst_cnt = &cfg->hooks.pre_compact_count;
                } else if (e == 4) {
                    dst = cfg->hooks.post_compact;
                    dst_cnt = &cfg->hooks.post_compact_count;
                } else if (e == 5) {
                    dst = cfg->hooks.session_start;
                    dst_cnt = &cfg->hooks.session_start_count;
                } else {
                    dst = cfg->hooks.user_prompt_submit;
                    dst_cnt = &cfg->hooks.user_prompt_submit_count;
                }
                if (csilk_json_is_string(node)) {
                    const char* cs = csilk_json_string_value(node);
                    if (cs && cs[0] && *dst_cnt < AI_MAX_HOOK_CMDS) {
                        if (dst_m) dst_m[*dst_cnt][0] = '\0';
                        snprintf(dst[(*dst_cnt)++], 512, "%s", cs);
                    }
                } else if (csilk_json_is_array(node)) {
                    size_t hn = csilk_json_array_size(node);
                    for (size_t hi = 0; hi < hn && *dst_cnt < AI_MAX_HOOK_CMDS; hi++) {
                        const csilk_json_t* item = csilk_json_array_get(node, hi);
                        if (csilk_json_is_string(item)) {
                            const char* cs = csilk_json_string_value(item);
                            if (cs && cs[0]) {
                                if (dst_m) dst_m[*dst_cnt][0] = '\0';
                                snprintf(dst[(*dst_cnt)++], 512, "%s", cs);
                            }
                        } else if (csilk_json_is_object(item)) {
                            const char* matcher = csilk_json_get_string(item, "matcher");
                            const char* direct_cmd = csilk_json_get_string(item, "command");
                            if (direct_cmd && direct_cmd[0]) {
                                if (dst_m) {
                                    snprintf(dst_m[*dst_cnt], 128, "%s", matcher ? matcher : "");
                                }
                                snprintf(dst[(*dst_cnt)++], 512, "%s", direct_cmd);
                            }
                            const csilk_json_t* sub_hooks = csilk_json_get_array(item, "hooks");
                            if (sub_hooks && csilk_json_is_array(sub_hooks)) {
                                size_t sn = csilk_json_array_size(sub_hooks);
                                for (size_t si = 0; si < sn && *dst_cnt < AI_MAX_HOOK_CMDS; si++) {
                                    const csilk_json_t* sh = csilk_json_array_get(sub_hooks, si);
                                    const char* scmd = csilk_json_is_string(sh)
                                                           ? csilk_json_string_value(sh)
                                                           : (csilk_json_is_object(sh)
                                                                  ? csilk_json_get_string(sh, "command")
                                                                  : NULL);
                                    if (scmd && scmd[0]) {
                                        if (dst_m) {
                                            snprintf(dst_m[*dst_cnt],
                                                     128,
                                                     "%s",
                                                     matcher ? matcher : "");
                                        }
                                        snprintf(dst[(*dst_cnt)++], 512, "%s", scmd);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    const csilk_json_t* feats = csilk_json_get_object(obj, "features");
    if (feats && csilk_json_is_object(feats)) {
        const csilk_json_t* fv = csilk_json_get(feats, "web_search");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_web_search = true;
            cfg->web_search = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "hooks");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_hooks_enabled = true;
            cfg->hooks_enabled = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "mcp_pool");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_mcp_pool = true;
            cfg->mcp_pool = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "subagents");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_subagents_enabled = true;
            cfg->subagents_enabled = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "auto_compact");
        if (fv && csilk_json_is_bool(fv)) {
            if (!csilk_json_bool_value(fv)) {
                cfg->auto_compact_pct = -1;
            } else if (cfg->auto_compact_pct <= 0) {
                cfg->auto_compact_pct = 80;
            }
        }
        fv = csilk_json_get(feats, "bell");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_bell = true;
            cfg->bell = csilk_json_bool_value(fv);
        }
        fv = csilk_json_get(feats, "thinking");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_thinking = true;
            cfg->enable_thinking = csilk_json_bool_value(fv);
        }
    }

    const csilk_json_t* sa_obj = csilk_json_get_object(obj, "subagents");
    const csilk_json_t* ag_obj = csilk_json_get_object(obj, "agents");
    const csilk_json_t* sa_sources[2] = {ag_obj, sa_obj};
    for (int src_i = 0; src_i < 2; src_i++) {
        const csilk_json_t* cur_sa = sa_sources[src_i];
        if (!cur_sa || !csilk_json_is_object(cur_sa)) {
            continue;
        }
        const csilk_json_t* sv = csilk_json_get(cur_sa, "max_concurrent");
        if (!sv) {
            sv = csilk_json_get(cur_sa, "max_threads");
        }
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 1 && v <= 8) {
                if (restricted && v > 4) {
                    v = 4;
                    cfg->workspace_trust_restricted = true;
                }
                cfg->subagent_max_concurrent = v;
            }
        }
        sv = csilk_json_get(cur_sa, "max_depth");
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 1 && v <= 3) {
                if (restricted && v > 1) {
                    v = 1;
                    cfg->workspace_trust_restricted = true;
                }
                cfg->subagent_max_depth = v;
            }
        }
        sv = csilk_json_get(cur_sa, "default_max_turns");
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 1 && v <= 30) {
                cfg->subagent_default_max_turns = v;
            }
        }
        const char* am = csilk_json_get_string(cur_sa, "auto_mode");
        if (am && am[0]) {
            if (strcasecmp(am, "off") == 0 || strcasecmp(am, "manual") == 0 ||
                strcasecmp(am, "false") == 0 || strcmp(am, "0") == 0) {
                cfg->has_subagent_auto_mode = true;
                snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "off");
            } else if (strcasecmp(am, "aggressive") == 0 || strcasecmp(am, "eager") == 0) {
                cfg->has_subagent_auto_mode = true;
                snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "aggressive");
            } else if (strcasecmp(am, "auto") == 0 || strcasecmp(am, "balanced") == 0 ||
                       strcasecmp(am, "on") == 0 || strcasecmp(am, "true") == 0 ||
                       strcmp(am, "1") == 0) {
                cfg->has_subagent_auto_mode = true;
                snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "auto");
            }
        }
    }

    const csilk_json_t* add_dirs = csilk_json_get_array(obj, "add_dirs");
    if (add_dirs && csilk_json_is_array(add_dirs)) {
        if (restricted) {
            cfg->workspace_trust_restricted = true;
        } else {
            size_t n = csilk_json_array_size(add_dirs);
            for (size_t i = 0; i < n; i++) {
                const csilk_json_t* it = csilk_json_array_get(add_dirs, i);
                const char*         ds = csilk_json_string_value(it);
                if (ds && ds[0]) {
                    add_extra_dir_unique(cfg, ds);
                }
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
            const char* just = csilk_json_get_string(it, "justification");
            ai_exec_rule_action_t parsed_act = parse_rule_action(act);
            if (restricted && parsed_act == AI_EXEC_RULE_ALLOW) {
                cfg->workspace_trust_restricted = true;
                continue;
            }
            add_or_replace_rule(cfg, pfx, parsed_act, just);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Zero-dependency Codex-compatible TOML subset parser                        */
/* -------------------------------------------------------------------------- */

static void
toml_skip_ws(const char** pp)
{
    while (**pp == ' ' || **pp == '\t') {
        (*pp)++;
    }
}

static void
toml_skip_ws_nl_comments(const char** pp)
{
    const char* p = *pp;
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        break;
    }
    *pp = p;
}

static size_t
toml_encode_utf8(unsigned int cp, char* out, size_t rem)
{
    if (cp <= 0x7F && rem >= 1) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7FF && rem >= 2) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF && rem >= 3) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cp <= 0x10FFFF && rem >= 4) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

static bool
toml_parse_hex_digits(const char** pp, int digits, unsigned int* out)
{
    unsigned int v = 0;
    const char*  p = *pp;
    for (int i = 0; i < digits; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= (unsigned int)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v |= (unsigned int)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            v |= (unsigned int)(c - 'A' + 10);
        } else {
            return false;
        }
    }
    *pp = p + digits;
    *out = v;
    return true;
}

static bool
toml_parse_string(const char** pp, char* out, size_t cap)
{
    toml_skip_ws(pp);
    const char* p = *pp;
    if (*p != '"' && *p != '\'') {
        return false;
    }
    char q = *p;
    bool is_multi = (p[0] == q && p[1] == q && p[2] == q);
    p += is_multi ? 3 : 1;
    if (is_multi) {
        if (*p == '\r' && p[1] == '\n') {
            p += 2;
        } else if (*p == '\n') {
            p++;
        }
    }
    size_t pos = 0;
    while (*p) {
        if (is_multi) {
            if (p[0] == q && p[1] == q && p[2] == q) {
                p += 3;
                if (out && cap > 0) {
                    out[pos] = '\0';
                }
                *pp = p;
                return true;
            }
        } else if (*p == q) {
            p++;
            if (out && cap > 0) {
                out[pos] = '\0';
            }
            *pp = p;
            return true;
        }
        char ch = *p++;
        if (q == '"' && ch == '\\' && *p) {
            char esc = *p++;
            if (is_multi && (esc == '\n' || (esc == '\r' && *p == '\n'))) {
                if (esc == '\r') {
                    p++;
                }
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
                    p++;
                }
                continue;
            }
            if (esc == 'n') {
                ch = '\n';
            } else if (esc == 't') {
                ch = '\t';
            } else if (esc == 'r') {
                ch = '\r';
            } else if (esc == 'b') {
                ch = '\b';
            } else if (esc == 'f') {
                ch = '\f';
            } else if (esc == 'u' || esc == 'U') {
                unsigned int cp = 0;
                int          nd = (esc == 'u') ? 4 : 8;
                if (toml_parse_hex_digits(&p, nd, &cp)) {
                    if (out && pos + 1 < cap) {
                        pos += toml_encode_utf8(cp, out + pos, cap - 1 - pos);
                    }
                    continue;
                }
                ch = esc;
            } else {
                ch = esc;
            }
        }
        if (out && pos + 1 < cap) {
            out[pos++] = ch;
        }
    }
    return false;
}

static bool
toml_parse_key_segment(const char** pp, char* out, size_t cap)
{
    toml_skip_ws(pp);
    if (**pp == '"' || **pp == '\'') {
        return toml_parse_string(pp, out, cap);
    }
    const char* p = *pp;
    size_t      pos = 0;
    while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '-')) {
        if (pos + 1 < cap) {
            out[pos++] = *p;
        }
        p++;
    }
    if (pos == 0) {
        return false;
    }
    out[pos] = '\0';
    *pp = p;
    return true;
}

static csilk_json_t*
toml_ensure_child_object(csilk_json_t* parent, const char* key)
{
    csilk_json_t* child = csilk_json_get_object(parent, key);
    if (child && csilk_json_is_object(child)) {
        return child;
    }
    csilk_json_t* created = csilk_json_object();
    if (!created) {
        return NULL;
    }
    if (csilk_json_get(parent, key)) {
        csilk_json_replace_object(parent, key, created);
    } else {
        csilk_json_add_object(parent, key, created);
    }
    return csilk_json_get_object(parent, key);
}

static void
toml_set_object_value(csilk_json_t* obj, const char* key, csilk_json_t* val)
{
    if (!obj || !key || !key[0] || !val) {
        csilk_json_free(val);
        return;
    }
    if (csilk_json_get(obj, key)) {
        csilk_json_replace_object(obj, key, val);
    } else {
        csilk_json_add_object(obj, key, val);
    }
}

static csilk_json_t*
toml_parse_value(const char** pp, int depth)
{
    if (depth > 8) {
        return NULL;
    }
    toml_skip_ws(pp);
    const char* p = *pp;
    if (*p == '"' || *p == '\'') {
        char* buf = (char*)malloc(16384);
        if (!buf) {
            return NULL;
        }
        bool ok = toml_parse_string(&p, buf, 16384);
        if (!ok) {
            free(buf);
            return NULL;
        }
        *pp = p;
        csilk_json_t* snode = csilk_json_string_new(buf);
        free(buf);
        return snode;
    }
    if (*p == '[') {
        p++;
        csilk_json_t* arr = csilk_json_array();
        while (*p) {
            toml_skip_ws_nl_comments(&p);
            if (*p == ']') {
                p++;
                *pp = p;
                return arr;
            }
            if (*p == ',') {
                p++;
                continue;
            }
            csilk_json_t* elem = toml_parse_value(&p, depth + 1);
            if (!elem) {
                break;
            }
            csilk_json_array_append(arr, elem);
        }
        *pp = p;
        return arr;
    }
    if (*p == '{') {
        p++;
        csilk_json_t* tbl = csilk_json_object();
        while (*p) {
            toml_skip_ws(&p);
            if (*p == '}') {
                p++;
                *pp = p;
                return tbl;
            }
            if (*p == ',') {
                p++;
                continue;
            }
            char key[256];
            if (!toml_parse_key_segment(&p, key, sizeof(key))) {
                break;
            }
            toml_skip_ws(&p);
            if (*p != '=') {
                break;
            }
            p++;
            csilk_json_t* v = toml_parse_value(&p, depth + 1);
            if (!v) {
                break;
            }
            toml_set_object_value(tbl, key, v);
        }
        *pp = p;
        return tbl;
    }
    if (strncmp(p, "true", 4) == 0 &&
        (!p[4] || isspace((unsigned char)p[4]) || p[4] == ',' || p[4] == ']' || p[4] == '}' || p[4] == '#')) {
        *pp = p + 4;
        return csilk_json_bool(true);
    }
    if (strncmp(p, "false", 5) == 0 &&
        (!p[5] || isspace((unsigned char)p[5]) || p[5] == ',' || p[5] == ']' || p[5] == '}' || p[5] == '#')) {
        *pp = p + 5;
        return csilk_json_bool(false);
    }
    /* Support TOML numeric underscores (e.g. 1_000_000 -> 1000000) */
    if (*p == '-' || *p == '+' || isdigit((unsigned char)*p)) {
        char        nbuf[128];
        size_t      npos = 0;
        const char* np = p;
        bool        valid_num = true;
        while (*np && (isalnum((unsigned char)*np) || *np == '_' || *np == '.' ||
                       *np == '-' || *np == '+')) {
            if (*np == '_') {
                np++;
                continue;
            }
            if (npos + 1 >= sizeof(nbuf)) {
                valid_num = false;
                break;
            }
            nbuf[npos++] = *np++;
        }
        nbuf[npos] = '\0';
        if (valid_num && npos > 0) {
            char*  endptr = NULL;
            double dval = strtod(nbuf, &endptr);
            if (endptr && *endptr == '\0') {
                *pp = np;
                return csilk_json_number(dval);
            }
        }
    }
    /* Bare word fallback */
    const char* s = p;
    while (*p && *p != '\n' && *p != '\r' && *p != '#' && *p != ',' && *p != ']' && *p != '}') {
        p++;
    }
    size_t len = (size_t)(p - s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        len--;
    }
    if (len == 0) {
        return NULL;
    }
    char* tmp = (char*)malloc(len + 1);
    if (!tmp) {
        return NULL;
    }
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    csilk_json_t* node = csilk_json_string_new(tmp);
    free(tmp);
    *pp = p;
    return node;
}

csilk_json_t*
pico_coding_toml_parse_file(const char* path)
{
    if (!path || !path[0]) {
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > 512 * 1024) {
        fclose(fp);
        return NULL;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = (st.st_size > 0) ? fread(buf, 1, (size_t)st.st_size, fp) : 0;
    fclose(fp);
    buf[n] = '\0';

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* cur_tbl = root;
    const char*   p = buf;

    while (*p) {
        toml_skip_ws_nl_comments(&p);
        if (!*p) {
            break;
        }
        if (*p == '[') {
            p++;
            bool is_arr_tbl = (*p == '[');
            if (is_arr_tbl) {
                p++;
            }
            char   t_segs[6][PATH_MAX];
            size_t t_cnt = 0;
            while (*p && *p != ']' && *p != '\n' && t_cnt < 6) {
                if (!toml_parse_key_segment(&p, t_segs[t_cnt], sizeof(t_segs[0]))) {
                    break;
                }
                t_cnt++;
                toml_skip_ws(&p);
                if (*p == '.') {
                    p++;
                    continue;
                }
                break;
            }
            while (*p && *p != '\n') {
                p++;
            }
            if (t_cnt == 0) {
                cur_tbl = root;
                continue;
            }
            csilk_json_t* tbl = root;
            for (size_t si = 0; si + 1 < t_cnt && tbl; si++) {
                csilk_json_t* existing = csilk_json_get(tbl, t_segs[si]);
                if (existing && csilk_json_is_array(existing) &&
                    csilk_json_array_size(existing) > 0) {
                    tbl = csilk_json_array_get(existing, csilk_json_array_size(existing) - 1);
                } else {
                    tbl = toml_ensure_child_object(tbl, t_segs[si]);
                }
            }
            if (!tbl) {
                cur_tbl = root;
            } else if (is_arr_tbl) {
                const char*   leaf = t_segs[t_cnt - 1];
                csilk_json_t* arr = csilk_json_get(tbl, leaf);
                if (!arr || !csilk_json_is_array(arr)) {
                    csilk_json_t* new_arr = csilk_json_array();
                    toml_set_object_value(tbl, leaf, new_arr);
                    arr = csilk_json_get(tbl, leaf);
                }
                csilk_json_t* item = csilk_json_object();
                if (arr && item) {
                    csilk_json_array_append(arr, item);
                    cur_tbl = csilk_json_array_get(arr, csilk_json_array_size(arr) - 1);
                } else {
                    csilk_json_free(item);
                    cur_tbl = root;
                }
            } else {
                cur_tbl = toml_ensure_child_object(tbl, t_segs[t_cnt - 1]);
                if (!cur_tbl) {
                    cur_tbl = root;
                }
            }
            continue;
        }

        /* Dotted key path = value */
        char   segs[6][PATH_MAX];
        size_t scnt = 0;
        while (*p && scnt < 6) {
            if (!toml_parse_key_segment(&p, segs[scnt], sizeof(segs[0]))) {
                break;
            }
            scnt++;
            toml_skip_ws(&p);
            if (*p == '.') {
                p++;
                continue;
            }
            break;
        }
        toml_skip_ws(&p);
        if (scnt == 0 || *p != '=') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        p++;
        csilk_json_t* val = toml_parse_value(&p, 0);
        if (val) {
            csilk_json_t* dst = cur_tbl;
            for (size_t i = 0; i + 1 < scnt && dst; i++) {
                dst = toml_ensure_child_object(dst, segs[i]);
            }
            if (dst) {
                toml_set_object_value(dst, segs[scnt - 1], val);
            } else {
                csilk_json_free(val);
            }
        }
        while (*p && *p != '\n') {
            p++;
        }
    }

    free(buf);
    return root;
}

static const char*
lookup_trust_in_doc(const csilk_json_t* doc, const char* ws_canon)
{
    const csilk_json_t* projects = doc ? csilk_json_get_object(doc, "projects") : NULL;
    if (!projects || !ws_canon || !ws_canon[0]) {
        return NULL;
    }
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", ws_canon);
    for (;;) {
        const csilk_json_t* entry = csilk_json_get_object(projects, cur);
        const char*         tl = entry ? csilk_json_get_string(entry, "trust_level") : NULL;
        if (tl && (strcasecmp(tl, "trusted") == 0 || strcasecmp(tl, "untrusted") == 0)) {
            return (strcasecmp(tl, "trusted") == 0) ? "trusted" : "untrusted";
        }
        if (strcmp(cur, "/") == 0) {
            break;
        }
        char* slash = strrchr(cur, '/');
        if (!slash) {
            break;
        }
        if (slash == cur) {
            cur[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
    return NULL;
}

const char*
pico_coding_config_get_trust(const char* workspace_root, char* out_buf, size_t cap)
{
    const char* level = "unset";
    if (!workspace_root || !workspace_root[0]) {
        if (out_buf && cap > 0) {
            snprintf(out_buf, cap, "%s", level);
        }
        return level;
    }
    char ws_canon[PATH_MAX];
    canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));
    char pico_home[PATH_MAX];
    if (get_pico_home(pico_home, sizeof(pico_home))) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/config.json", pico_home) < (int)sizeof(path)) {
            csilk_json_t* doc = read_json_file(path);
            const char*   tl = lookup_trust_in_doc(doc, ws_canon);
            if (tl) {
                level = tl;
            }
            csilk_json_free(doc);
        }
        if (strcmp(level, "unset") == 0 &&
            snprintf(path, sizeof(path), "%s/config.toml", pico_home) < (int)sizeof(path)) {
            csilk_json_t* doc = pico_coding_toml_parse_file(path);
            const char*   tl = lookup_trust_in_doc(doc, ws_canon);
            if (tl) {
                level = tl;
            }
            csilk_json_free(doc);
        }
    }
    if (strcmp(level, "unset") == 0 && !getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        char path[PATH_MAX];
        if (home && home[0] &&
            snprintf(path, sizeof(path), "%s/.codex/config.toml", home) < (int)sizeof(path)) {
            csilk_json_t* doc = pico_coding_toml_parse_file(path);
            const char*   tl = lookup_trust_in_doc(doc, ws_canon);
            if (tl) {
                level = tl;
            }
            csilk_json_free(doc);
        }
    }
    if (out_buf && cap > 0) {
        snprintf(out_buf, cap, "%s", level);
    }
    return level;
}

bool
pico_coding_config_is_workspace_restricted(const char* workspace_root)
{
    char tl[16] = {0};
    pico_coding_config_get_trust(workspace_root, tl, sizeof(tl));
    if (strcmp(tl, "trusted") == 0) {
        return false;
    }
    if (strcmp(tl, "untrusted") == 0) {
        return true;
    }
    /* Fail-closed default on "unset" workspaces; opt out only via PICO_AGENT_STRICT_TRUST=0 */
    const char* strict = getenv("PICO_AGENT_STRICT_TRUST");
    if (strict && strcmp(strict, "0") == 0) {
        return false;
    }
    return true;
}

static int
resolve_config_target_path(bool        workspace,
                           const char* workspace_root,
                           char*       out_dir,
                           size_t      dir_cap,
                           char*       out_path,
                           size_t      path_cap,
                           char*       err_buf,
                           size_t      err_cap)
{
    if (workspace) {
        if (!workspace_root || !workspace_root[0]) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "workspace_root is required");
            }
            return -1;
        }
        char ws_canon[PATH_MAX];
        canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));
        if (snprintf(out_dir, dir_cap, "%s/.pico-agent", ws_canon) >= (int)dir_cap) {
            return -1;
        }
    } else {
        if (!get_pico_home(out_dir, dir_cap)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "cannot resolve PICO_AGENT_HOME");
            }
            return -1;
        }
    }
    if (ensure_dir_recursive_cfg(out_dir) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to create config directory: %s", out_dir);
        }
        return -1;
    }
    if (snprintf(out_path, path_cap, "%s/config.json", out_dir) >= (int)path_cap) {
        return -1;
    }
    return 0;
}

int
pico_coding_config_set_trust(const char* workspace_root,
                             bool        trusted,
                             char*       err_buf,
                             size_t      err_cap)
{
    if (!workspace_root || !workspace_root[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "workspace_root is required");
        }
        return -1;
    }
    char dir[PATH_MAX];
    char cfg_path[PATH_MAX];
    if (resolve_config_target_path(false, NULL, dir, sizeof(dir), cfg_path, sizeof(cfg_path),
                                   err_buf, err_cap) != 0) {
        return -1;
    }
    char ws_canon[PATH_MAX];
    canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));

    csilk_json_t* doc = read_json_file(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        doc = csilk_json_object();
    }
    csilk_json_t* next = csilk_json_object();
    csilk_json_t* next_projects = csilk_json_object();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(doc, i);
        const csilk_json_t* v = csilk_json_object_val(doc, i);
        if (!k || !v) {
            continue;
        }
        if (strcmp(k, "projects") == 0 && csilk_json_is_object(v)) {
            size_t pn = csilk_json_object_size(v);
            for (size_t j = 0; j < pn; j++) {
                const char*         pk = csilk_json_object_key(v, j);
                const csilk_json_t* pv = csilk_json_object_val(v, j);
                if (!pk || !pv || strcmp(pk, ws_canon) == 0) {
                    continue;
                }
                csilk_json_t* cp = csilk_json_copy(pv);
                if (cp) {
                    csilk_json_add_object(next_projects, pk, cp);
                }
            }
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) {
            csilk_json_add_object(next, k, cp);
        }
    }
    csilk_json_free(doc);

    csilk_json_t* pentry = csilk_json_object();
    csilk_json_add_string(pentry, "trust_level", trusted ? "trusted" : "untrusted");
    csilk_json_add_object(next_projects, ws_canon, pentry);
    csilk_json_add_object(next, "projects", next_projects);

    int rc = write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
}

int
pico_coding_config_persist_exec_rule(const char*           prefix,
                                     ai_exec_rule_action_t action,
                                     bool                  workspace,
                                     const char*           workspace_root,
                                     char*                 err_buf,
                                     size_t                err_cap)
{
    if (!prefix || !prefix[0] || action == AI_EXEC_RULE_NONE) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid exec_policy rule prefix or action");
        }
        return -1;
    }
    char dir[PATH_MAX];
    char cfg_path[PATH_MAX];
    if (resolve_config_target_path(workspace, workspace_root, dir, sizeof(dir),
                                   cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
        return -1;
    }

    csilk_json_t* doc = read_json_file(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        doc = csilk_json_object();
    }
    csilk_json_t* next = csilk_json_object();
    csilk_json_t* next_rules = csilk_json_array();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(doc, i);
        const csilk_json_t* v = csilk_json_object_val(doc, i);
        if (!k || !v) {
            continue;
        }
        if (strcmp(k, "exec_policy") == 0 && csilk_json_is_array(v)) {
            size_t rn = csilk_json_array_size(v);
            for (size_t j = 0; j < rn; j++) {
                const csilk_json_t* it = csilk_json_array_get(v, j);
                const char*         ep = it ? csilk_json_get_string(it, "prefix") : NULL;
                if (ep && strcmp(ep, prefix) == 0) {
                    continue;
                }
                csilk_json_t* cp = csilk_json_copy(it);
                if (cp) {
                    csilk_json_array_append(next_rules, cp);
                }
            }
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) {
            csilk_json_add_object(next, k, cp);
        }
    }
    csilk_json_free(doc);

    csilk_json_t* rule = csilk_json_object();
    csilk_json_add_string(rule, "prefix", prefix);
    csilk_json_add_string(rule, "action", action_to_str(action));
    csilk_json_array_append(next_rules, rule);
    csilk_json_add_array(next, "exec_policy", next_rules);

    int rc = write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
}

int
pico_coding_config_remove_exec_rule(const char* prefix,
                                    bool        workspace,
                                    const char* workspace_root,
                                    char*       err_buf,
                                    size_t      err_cap)
{
    if (!prefix || !prefix[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "prefix is required");
        }
        return -1;
    }
    char dir[PATH_MAX];
    char cfg_path[PATH_MAX];
    if (resolve_config_target_path(workspace, workspace_root, dir, sizeof(dir),
                                   cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
        return -1;
    }

    csilk_json_t* doc = read_json_file(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "rule not found: %s", prefix);
        }
        return -1;
    }
    bool          removed = false;
    csilk_json_t* next = csilk_json_object();
    csilk_json_t* next_rules = csilk_json_array();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(doc, i);
        const csilk_json_t* v = csilk_json_object_val(doc, i);
        if (!k || !v) {
            continue;
        }
        if (strcmp(k, "exec_policy") == 0 && csilk_json_is_array(v)) {
            size_t rn = csilk_json_array_size(v);
            for (size_t j = 0; j < rn; j++) {
                const csilk_json_t* it = csilk_json_array_get(v, j);
                const char*         ep = it ? csilk_json_get_string(it, "prefix") : NULL;
                if (ep && strcmp(ep, prefix) == 0) {
                    removed = true;
                    continue;
                }
                csilk_json_t* cp = csilk_json_copy(it);
                if (cp) {
                    csilk_json_array_append(next_rules, cp);
                }
            }
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) {
            csilk_json_add_object(next, k, cp);
        }
    }
    csilk_json_free(doc);
    csilk_json_add_array(next, "exec_policy", next_rules);

    if (!removed) {
        csilk_json_free(next);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "rule not found: %s", prefix);
        }
        return -1;
    }
    int rc = write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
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
    snprintf(out->workspace_trust_level, sizeof(out->workspace_trust_level), "unset");

    csilk_json_t* codex_user_toml = NULL;
    csilk_json_t* user_toml = NULL;
    csilk_json_t* user_doc = NULL;
    csilk_json_t* ws_codex_toml = NULL;
    csilk_json_t* ws_toml = NULL;
    csilk_json_t* ws_doc = NULL;

    if (!getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        char path[PATH_MAX];
        if (home && home[0] &&
            snprintf(path, sizeof(path), "%s/.codex/config.toml", home) < (int)sizeof(path)) {
            codex_user_toml = pico_coding_toml_parse_file(path);
        }
    }

    char pico_home[PATH_MAX] = {0};
    if (get_pico_home(pico_home, sizeof(pico_home))) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/config.toml", pico_home) < (int)sizeof(path)) {
            user_toml = pico_coding_toml_parse_file(path);
        }
        if (snprintf(path, sizeof(path), "%s/config.json", pico_home) < (int)sizeof(path)) {
            user_doc = read_json_file(path);
        }
    }
    if (workspace_root && workspace_root[0]) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/.codex/config.toml", workspace_root) <
            (int)sizeof(path)) {
            ws_codex_toml = pico_coding_toml_parse_file(path);
        }
        if (snprintf(path, sizeof(path), "%s/.pico-agent/config.toml", workspace_root) <
            (int)sizeof(path)) {
            ws_toml = pico_coding_toml_parse_file(path);
        }
        if (snprintf(path, sizeof(path), "%s/.pico-agent/config.json", workspace_root) <
            (int)sizeof(path)) {
            ws_doc = read_json_file(path);
        }
    }

    if (codex_user_toml) {
        apply_json_layer(codex_user_toml, out, false);
    }
    if (user_toml) {
        apply_json_layer(user_toml, out, false);
    }
    if (user_doc) {
        apply_json_layer(user_doc, out, false);
    }

    bool ws_restricted = false;
    if (workspace_root && workspace_root[0]) {
        char ws_canon[PATH_MAX];
        canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));
        const csilk_json_t* trust_docs[3] = {user_doc, user_toml, codex_user_toml};
        const char*         tl = NULL;
        for (int ti = 0; ti < 3 && !tl; ti++) {
            tl = lookup_trust_in_doc(trust_docs[ti], ws_canon);
        }
        if (tl && strcmp(tl, "trusted") == 0) {
            snprintf(out->workspace_trust_level, sizeof(out->workspace_trust_level), "trusted");
            ws_restricted = false;
        } else if (tl && strcmp(tl, "untrusted") == 0) {
            snprintf(out->workspace_trust_level, sizeof(out->workspace_trust_level), "untrusted");
            ws_restricted = true;
        } else {
            snprintf(out->workspace_trust_level, sizeof(out->workspace_trust_level), "unset");
            const char* strict = getenv("PICO_AGENT_STRICT_TRUST");
            ws_restricted = !(strict && strcmp(strict, "0") == 0);
        }
    }

    if (ws_codex_toml) {
        apply_json_layer(ws_codex_toml, out, ws_restricted);
    }
    if (ws_toml) {
        apply_json_layer(ws_toml, out, ws_restricted);
    }
    if (ws_doc) {
        apply_json_layer(ws_doc, out, ws_restricted);
    }

    const char* active_profile =
        (profile_override && profile_override[0]) ? profile_override : out->profile;
    if (active_profile && active_profile[0]) {
        snprintf(out->profile, sizeof(out->profile), "%s", active_profile);
        csilk_json_t* pdocs[6] = {
            codex_user_toml, user_toml, user_doc, ws_codex_toml, ws_toml, ws_doc};
        bool          prestr[6] = {false, false, false, ws_restricted, ws_restricted, ws_restricted};
        for (int pi = 0; pi < 6; pi++) {
            if (!pdocs[pi]) {
                continue;
            }
            const csilk_json_t* profiles = csilk_json_get_object(pdocs[pi], "profiles");
            const csilk_json_t* prof =
                profiles ? csilk_json_get_object(profiles, active_profile) : NULL;
            if (prof) {
                apply_json_layer(prof, out, prestr[pi]);
            }
        }
    }

    /* Load Codex-style Starlark-subset .rules files */
    if (!getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        if (home && home[0]) {
            char codex_rules[PATH_MAX];
            if (snprintf(codex_rules, sizeof(codex_rules), "%s/.codex/rules", home) <
                (int)sizeof(codex_rules)) {
                load_rules_dir_into_cfg(out, codex_rules, false);
            }
        }
    }
    if (pico_home[0]) {
        char home_rules[PATH_MAX];
        if (snprintf(home_rules, sizeof(home_rules), "%s/rules", pico_home) <
            (int)sizeof(home_rules)) {
            load_rules_dir_into_cfg(out, home_rules, false);
        }
    }
    if (workspace_root && workspace_root[0]) {
        char ws_codex_rules[PATH_MAX];
        char ws_pico_rules[PATH_MAX];
        if (snprintf(ws_codex_rules, sizeof(ws_codex_rules), "%s/.codex/rules", workspace_root) <
            (int)sizeof(ws_codex_rules)) {
            load_rules_dir_into_cfg(out, ws_codex_rules, ws_restricted);
        }
        if (snprintf(ws_pico_rules, sizeof(ws_pico_rules), "%s/.pico-agent/rules", workspace_root) <
            (int)sizeof(ws_pico_rules)) {
            load_rules_dir_into_cfg(out, ws_pico_rules, ws_restricted);
        }
    }

    csilk_json_free(codex_user_toml);
    csilk_json_free(user_toml);
    csilk_json_free(user_doc);
    csilk_json_free(ws_codex_toml);
    csilk_json_free(ws_toml);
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
        if (v <= 0 || v > AI_CODING_MAX_TURNS_LIMIT) {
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
    if (strcmp(key, "tui_mouse_scroll") == 0 || strcmp(key, "tui.mouse_scroll") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->tui_mouse_scroll = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->tui_mouse_scroll = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "tui.theme") == 0 || strcmp(key, "tui_theme") == 0) {
        if (strcasecmp(val, "codex") == 0 || strcasecmp(val, "nord") == 0 ||
            strcasecmp(val, "mono") == 0) {
            snprintf(cfg->tui_theme,
                     sizeof(cfg->tui_theme),
                     "%s",
                     strcasecmp(val, "nord") == 0 ? "nord"
                                                  : (strcasecmp(val, "mono") == 0 ? "mono" : "codex"));
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "web_search_mode") == 0) {
        if (strcasecmp(val, "live") == 0 || strcasecmp(val, "cached") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = true;
            snprintf(cfg->web_search_mode,
                     sizeof(cfg->web_search_mode),
                     "%s",
                     strcasecmp(val, "cached") == 0 ? "cached" : "live");
            return 0;
        }
        if (strcasecmp(val, "disabled") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = false;
            snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "agents.max_threads") == 0 || strcmp(key, "agents.max_concurrent") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 8) {
            return -1;
        }
        cfg->subagent_max_concurrent = v;
        return 0;
    }
    if (strcmp(key, "agents.max_depth") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 3) {
            return -1;
        }
        cfg->subagent_max_depth = v;
        return 0;
    }
    if (strcmp(key, "sandbox_workspace_write.network_access") == 0 ||
        strcmp(key, "sandbox_network_access") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_sandbox_network = true;
            cfg->sandbox_network_access = true;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_sandbox_network = true;
            cfg->sandbox_network_access = false;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "sandbox_workspace_write.writable_roots") == 0) {
        if (!val[0]) {
            return -1;
        }
        add_extra_dir_unique(cfg, val);
        return 0;
    }
    if (strcmp(key, "project_doc_max_bytes") == 0) {
        int v = atoi(val);
        if (v < 4096 || v > 131072) {
            return -1;
        }
        cfg->project_doc_max_bytes = v;
        return 0;
    }
    if (strcmp(key, "model_verbosity") == 0) {
        if (strcasecmp(val, "low") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "low");
            return 0;
        }
        if (strcasecmp(val, "medium") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "medium");
            return 0;
        }
        if (strcasecmp(val, "high") == 0) {
            snprintf(cfg->model_verbosity, sizeof(cfg->model_verbosity), "high");
            return 0;
        }
        if (strcasecmp(val, "default") == 0 || strcasecmp(val, "auto") == 0) {
            cfg->model_verbosity[0] = '\0';
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "hide_agent_reasoning") == 0) {
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = false;
            return 0;
        }
        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = true;
            return 0;
        }
        return -1;
    }
    if (strcmp(key, "history.persistence") == 0 || strcmp(key, "history_persistence") == 0) {
        if (strcasecmp(val, "none") == 0) {
            cfg->history_disabled = true;
            return 0;
        }
        if (strcasecmp(val, "save-all") == 0 || strcasecmp(val, "save_all") == 0) {
            cfg->history_disabled = false;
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
    if (strcmp(key, "personality") == 0) {
        if (strcasecmp(val, "pragmatic") != 0 && strcasecmp(val, "friendly") != 0 &&
            strcasecmp(val, "terse") != 0) {
            return -1;
        }
        snprintf(cfg->personality, sizeof(cfg->personality), "%s", val);
        return 0;
    }
    if (strcmp(key, "developer_instructions") == 0) {
        snprintf(cfg->developer_instructions, sizeof(cfg->developer_instructions), "%s", val);
        return 0;
    }
    if (strcmp(key, "model_instructions_file") == 0) {
        snprintf(cfg->model_instructions_file, sizeof(cfg->model_instructions_file), "%s", val);
        return 0;
    }
    if (strcmp(key, "subagents.max_concurrent") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 8) {
            return -1;
        }
        cfg->subagent_max_concurrent = v;
        return 0;
    }
    if (strcmp(key, "subagents.max_depth") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 3) {
            return -1;
        }
        cfg->subagent_max_depth = v;
        return 0;
    }
    if (strcmp(key, "subagents.default_max_turns") == 0) {
        int v = atoi(val);
        if (v < 1 || v > 30) {
            return -1;
        }
        cfg->subagent_default_max_turns = v;
        return 0;
    }
    if (strcmp(key, "subagents.auto_mode") == 0) {
        if (strcasecmp(val, "off") == 0 || strcasecmp(val, "manual") == 0 ||
            strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0) {
            cfg->has_subagent_auto_mode = true;
            snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "off");
            return 0;
        }
        if (strcasecmp(val, "aggressive") == 0 || strcasecmp(val, "eager") == 0) {
            cfg->has_subagent_auto_mode = true;
            snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "aggressive");
            return 0;
        }
        if (strcasecmp(val, "auto") == 0 || strcasecmp(val, "balanced") == 0 ||
            strcasecmp(val, "on") == 0 || strcasecmp(val, "true") == 0 ||
            strcmp(val, "1") == 0) {
            cfg->has_subagent_auto_mode = true;
            snprintf(cfg->subagent_auto_mode, sizeof(cfg->subagent_auto_mode), "auto");
            return 0;
        }
        return -1;
    }
    if (strncmp(key, "features.", 9) == 0) {
        const char* fn = key + 9;
        bool        on = false;
        if (strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0) {
            on = true;
        } else if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 ||
                   strcasecmp(val, "off") == 0) {
            on = false;
        } else {
            return -1;
        }
        if (strcmp(fn, "web_search") == 0) {
            cfg->has_web_search = true;
            cfg->web_search = on;
            return 0;
        }
        if (strcmp(fn, "hooks") == 0) {
            cfg->has_hooks_enabled = true;
            cfg->hooks_enabled = on;
            return 0;
        }
        if (strcmp(fn, "mcp_pool") == 0) {
            cfg->has_mcp_pool = true;
            cfg->mcp_pool = on;
            return 0;
        }
        if (strcmp(fn, "subagents") == 0) {
            cfg->has_subagents_enabled = true;
            cfg->subagents_enabled = on;
            return 0;
        }
        if (strcmp(fn, "auto_compact") == 0) {
            cfg->auto_compact_pct = on ? 80 : -1;
            return 0;
        }
        if (strcmp(fn, "bell") == 0) {
            cfg->has_bell = true;
            cfg->bell = on;
            return 0;
        }
        if (strcmp(fn, "thinking") == 0) {
            cfg->has_thinking = true;
            cfg->enable_thinking = on;
            return 0;
        }
        return -1;
    }
    return -1;
}

int
pico_coding_config_set_subagent_auto_mode(const char* mode,
                                          bool        workspace,
                                          const char* workspace_root,
                                          char*       err_buf,
                                          size_t      err_cap)
{
    const char* norm = NULL;
    if (mode && mode[0]) {
        if (strcasecmp(mode, "off") == 0 || strcasecmp(mode, "manual") == 0 ||
            strcasecmp(mode, "false") == 0 || strcmp(mode, "0") == 0) {
            norm = "off";
        } else if (strcasecmp(mode, "aggressive") == 0 || strcasecmp(mode, "eager") == 0) {
            norm = "aggressive";
        } else if (strcasecmp(mode, "auto") == 0 || strcasecmp(mode, "balanced") == 0 ||
                   strcasecmp(mode, "on") == 0 || strcasecmp(mode, "true") == 0 ||
                   strcmp(mode, "1") == 0) {
            norm = "auto";
        }
    }
    if (!norm) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid subagents.auto_mode (expected off|auto|aggressive)");
        }
        return -1;
    }
    char dir[PATH_MAX];
    char cfg_path[PATH_MAX];
    if (resolve_config_target_path(workspace, workspace_root, dir, sizeof(dir),
                                   cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
        return -1;
    }
    csilk_json_t* doc = read_json_file(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        doc = csilk_json_object();
    }
    csilk_json_t* next = csilk_json_object();
    csilk_json_t* next_sa = csilk_json_object();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(doc, i);
        const csilk_json_t* v = csilk_json_object_val(doc, i);
        if (!k || !v) {
            continue;
        }
        if (strcmp(k, "subagents") == 0 && csilk_json_is_object(v)) {
            size_t sn = csilk_json_object_size(v);
            for (size_t si = 0; si < sn; si++) {
                const char*         sk = csilk_json_object_key(v, si);
                const csilk_json_t* sv = csilk_json_object_val(v, si);
                if (!sk || !sv || strcmp(sk, "auto_mode") == 0) {
                    continue;
                }
                csilk_json_t* scp = csilk_json_copy(sv);
                if (scp) {
                    csilk_json_add_object(next_sa, sk, scp);
                }
            }
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) {
            csilk_json_add_object(next, k, cp);
        }
    }
    csilk_json_free(doc);
    csilk_json_add_string(next_sa, "auto_mode", norm);
    csilk_json_add_object(next, "subagents", next_sa);

    int rc = write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
}

int
pico_coding_config_set_feature(const char* name,
                               bool        enabled,
                               bool        workspace,
                               const char* workspace_root,
                               char*       err_buf,
                               size_t      err_cap)
{
    if (!name || !name[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "feature name is required");
        }
        return -1;
    }
    if (strcmp(name, "web_search") != 0 && strcmp(name, "hooks") != 0 &&
        strcmp(name, "mcp_pool") != 0 && strcmp(name, "auto_compact") != 0 &&
        strcmp(name, "bell") != 0 && strcmp(name, "thinking") != 0 &&
        strcmp(name, "subagents") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "unknown feature: %s", name);
        }
        return -1;
    }
    char dir[PATH_MAX];
    char cfg_path[PATH_MAX];
    if (resolve_config_target_path(workspace, workspace_root, dir, sizeof(dir),
                                   cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
        return -1;
    }
    csilk_json_t* doc = read_json_file(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        doc = csilk_json_object();
    }
    csilk_json_t* next = csilk_json_object();
    csilk_json_t* next_feats = csilk_json_object();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(doc, i);
        const csilk_json_t* v = csilk_json_object_val(doc, i);
        if (!k || !v) {
            continue;
        }
        if (strcmp(k, "features") == 0 && csilk_json_is_object(v)) {
            size_t fn = csilk_json_object_size(v);
            for (size_t j = 0; j < fn; j++) {
                const char*         fk = csilk_json_object_key(v, j);
                const csilk_json_t* fv = csilk_json_object_val(v, j);
                if (!fk || !fv || strcmp(fk, name) == 0) {
                    continue;
                }
                csilk_json_t* cp = csilk_json_copy(fv);
                if (cp) {
                    csilk_json_add_object(next_feats, fk, cp);
                }
            }
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) {
            csilk_json_add_object(next, k, cp);
        }
    }
    csilk_json_free(doc);
    csilk_json_add_bool(next_feats, name, enabled);
    csilk_json_add_object(next, "features", next_feats);

    int rc = write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
}

int
pico_coding_config_set_key(const char* key,
                           const char* value,
                           bool        workspace,
                           const char* workspace_root,
                           char*       err_buf,
                           size_t      err_cap)
{
    if (!key || !key[0] || !value) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "key and value are required");
        }
        return -1;
    }
    char dir[PATH_MAX];
    char cfg_path[PATH_MAX];
    if (resolve_config_target_path(workspace, workspace_root, dir, sizeof(dir),
                                   cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
        return -1;
    }
    csilk_json_t* doc = read_json_file(cfg_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        doc = csilk_json_object();
    }
    csilk_json_t* next = csilk_json_object();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char*         k = csilk_json_object_key(doc, i);
        const csilk_json_t* v = csilk_json_object_val(doc, i);
        if (!k || !v || strcmp(k, key) == 0) {
            continue;
        }
        csilk_json_t* cp = csilk_json_copy(v);
        if (cp) {
            csilk_json_add_object(next, k, cp);
        }
    }
    csilk_json_free(doc);
    csilk_json_add_string(next, key, value);
    int rc = write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
}

static int
resolve_auth_path(char* out_path, size_t path_cap, bool create_dir, char* err_buf, size_t err_cap)
{
    char dir[PATH_MAX];
    if (!get_pico_home(dir, sizeof(dir))) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "cannot resolve PICO_AGENT_HOME");
        }
        return -1;
    }
    if (create_dir && ensure_dir_recursive_cfg(dir) != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to create home directory: %s", dir);
        }
        return -1;
    }
    if (snprintf(out_path, path_cap, "%s/auth.json", dir) >= (int)path_cap) {
        return -1;
    }
    return 0;
}

static void
mask_api_key(const char* key, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    if (!key || !key[0]) {
        out[0] = '\0';
        return;
    }
    size_t len = strlen(key);
    if (len <= 8) {
        snprintf(out, cap, "****");
        return;
    }
    snprintf(out, cap, "%.3s...%s", key, key + len - 4);
}

int
pico_coding_auth_save(const char* provider,
                      const char* api_key,
                      const char* base_url,
                      const char* model,
                      char*       err_buf,
                      size_t      err_cap)
{
    if (!api_key || !api_key[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "api_key is required");
        }
        return -1;
    }
    const char* prov = (provider && provider[0]) ? provider : "openai";
    char        auth_path[PATH_MAX];
    if (resolve_auth_path(auth_path, sizeof(auth_path), true, err_buf, err_cap) != 0) {
        return -1;
    }

    csilk_json_t* doc = read_json_file(auth_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        doc = csilk_json_object();
    }
    csilk_json_t*       next = csilk_json_object();
    csilk_json_t*       next_provs = csilk_json_object();
    const csilk_json_t* old_provs = csilk_json_get_object(doc, "providers");
    if (old_provs && csilk_json_is_object(old_provs)) {
        size_t pn = csilk_json_object_size(old_provs);
        for (size_t i = 0; i < pn; i++) {
            const char*         pk = csilk_json_object_key(old_provs, i);
            const csilk_json_t* pv = csilk_json_object_val(old_provs, i);
            if (!pk || !pv || strcmp(pk, prov) == 0) {
                continue;
            }
            csilk_json_t* cp = csilk_json_copy(pv);
            if (cp) {
                csilk_json_add_object(next_provs, pk, cp);
            }
        }
    }
    csilk_json_free(doc);

    csilk_json_t* entry = csilk_json_object();
    csilk_json_add_string(entry, "api_key", api_key);
    if (base_url && base_url[0]) {
        csilk_json_add_string(entry, "base_url", base_url);
    }
    if (model && model[0]) {
        csilk_json_add_string(entry, "model", model);
    }
    csilk_json_add_object(next_provs, prov, entry);
    csilk_json_add_string(next, "default_provider", prov);
    csilk_json_add_object(next, "providers", next_provs);

    int rc = write_json_file_atomic(auth_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", auth_path);
    }
    return rc;
}

int
pico_coding_auth_load(const char* provider_override,
                      char*       out_provider,
                      size_t      prov_cap,
                      char*       out_api_key,
                      size_t      key_cap,
                      char*       out_base_url,
                      size_t      url_cap,
                      char*       out_model,
                      size_t      model_cap)
{
    if (out_provider && prov_cap > 0) out_provider[0] = '\0';
    if (out_api_key && key_cap > 0) out_api_key[0] = '\0';
    if (out_base_url && url_cap > 0) out_base_url[0] = '\0';
    if (out_model && model_cap > 0) out_model[0] = '\0';

    char auth_path[PATH_MAX];
    if (resolve_auth_path(auth_path, sizeof(auth_path), false, NULL, 0) == 0) {
        csilk_json_t* doc = read_json_file(auth_path);
        if (doc && csilk_json_is_object(doc)) {
            const csilk_json_t* provs = csilk_json_get_object(doc, "providers");
            if (provs && csilk_json_is_object(provs)) {
                const char* pick = (provider_override && provider_override[0])
                                       ? provider_override
                                       : csilk_json_get_string(doc, "default_provider");
                const csilk_json_t* entry =
                    (pick && pick[0]) ? csilk_json_get_object(provs, pick) : NULL;
                if (!entry && (!provider_override || !provider_override[0]) &&
                    csilk_json_object_size(provs) > 0) {
                    pick = csilk_json_object_key(provs, 0);
                    entry = csilk_json_object_val(provs, 0);
                }
                const char* key =
                    (entry && csilk_json_is_object(entry)) ? csilk_json_get_string(entry, "api_key") : NULL;
                if (key && key[0]) {
                    if (out_provider && prov_cap > 0) {
                        snprintf(out_provider, prov_cap, "%s", pick ? pick : "openai");
                    }
                    if (out_api_key && key_cap > 0) {
                        snprintf(out_api_key, key_cap, "%s", key);
                    }
                    const char* bu = csilk_json_get_string(entry, "base_url");
                    if (out_base_url && url_cap > 0 && bu) {
                        snprintf(out_base_url, url_cap, "%s", bu);
                    }
                    const char* md = csilk_json_get_string(entry, "model");
                    if (out_model && model_cap > 0 && md) {
                        snprintf(out_model, model_cap, "%s", md);
                    }
                    csilk_json_free(doc);
                    return 0;
                }
            }
        }
        csilk_json_free(doc);
    }

    /* Fallback to ~/.codex/auth.json when PICO_AGENT_HOME is unset */
    if (!getenv("PICO_AGENT_HOME") &&
        (!provider_override || !provider_override[0] || strcasecmp(provider_override, "openai") == 0)) {
        const char* home = getenv("HOME");
        char        codex_auth[PATH_MAX];
        if (home && home[0] &&
            snprintf(codex_auth, sizeof(codex_auth), "%s/.codex/auth.json", home) <
                (int)sizeof(codex_auth)) {
            csilk_json_t* cdoc = read_json_file(codex_auth);
            const char*   ckey = cdoc ? csilk_json_get_string(cdoc, "OPENAI_API_KEY") : NULL;
            if (ckey && ckey[0]) {
                if (out_provider && prov_cap > 0) {
                    snprintf(out_provider, prov_cap, "openai");
                }
                if (out_api_key && key_cap > 0) {
                    snprintf(out_api_key, key_cap, "%s", ckey);
                }
                csilk_json_free(cdoc);
                return 0;
            }
            csilk_json_free(cdoc);
        }
    }
    return -1;
}

int
pico_coding_auth_remove(const char* provider_or_null, char* err_buf, size_t err_cap)
{
    char auth_path[PATH_MAX];
    if (resolve_auth_path(auth_path, sizeof(auth_path), false, err_buf, err_cap) != 0) {
        return -1;
    }
    if (!provider_or_null || !provider_or_null[0]) {
        if (unlink(auth_path) != 0 && errno != ENOENT) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "failed to remove %s", auth_path);
            }
            return -1;
        }
        return 0;
    }
    csilk_json_t* doc = read_json_file(auth_path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return 0;
    }
    const csilk_json_t* old_provs = csilk_json_get_object(doc, "providers");
    csilk_json_t*       next = csilk_json_object();
    csilk_json_t*       next_provs = csilk_json_object();
    const char*         def_prov = csilk_json_get_string(doc, "default_provider");
    const char*         first_remaining = NULL;
    if (old_provs && csilk_json_is_object(old_provs)) {
        size_t pn = csilk_json_object_size(old_provs);
        for (size_t i = 0; i < pn; i++) {
            const char*         pk = csilk_json_object_key(old_provs, i);
            const csilk_json_t* pv = csilk_json_object_val(old_provs, i);
            if (!pk || !pv || strcmp(pk, provider_or_null) == 0) {
                continue;
            }
            if (!first_remaining) {
                first_remaining = pk;
            }
            csilk_json_t* cp = csilk_json_copy(pv);
            if (cp) {
                csilk_json_add_object(next_provs, pk, cp);
            }
        }
    }
    if (csilk_json_object_size(next_provs) == 0) {
        csilk_json_free(next_provs);
        csilk_json_free(next);
        csilk_json_free(doc);
        (void)unlink(auth_path);
        return 0;
    }
    const char* next_def =
        (def_prov && strcmp(def_prov, provider_or_null) != 0) ? def_prov : first_remaining;
    if (next_def) {
        csilk_json_add_string(next, "default_provider", next_def);
    }
    csilk_json_add_object(next, "providers", next_provs);
    csilk_json_free(doc);
    int rc = write_json_file_atomic(auth_path, next);
    csilk_json_free(next);
    return rc;
}

char*
pico_coding_auth_status_json(void)
{
    csilk_json_t* out = csilk_json_object();
    char          auth_path[PATH_MAX] = {0};
    bool          have_path = (resolve_auth_path(auth_path, sizeof(auth_path), false, NULL, 0) == 0);
    csilk_json_t* doc = have_path ? read_json_file(auth_path) : NULL;

    const char* env_key = getenv("AI_API_KEY");
    if (!env_key || !env_key[0]) {
        env_key = getenv("OPENAI_API_KEY");
    }
    csilk_json_add_bool(out, "env_api_key_set", env_key && env_key[0]);
    if (have_path) {
        csilk_json_add_string(out, "auth_file", auth_path);
    }
    const char* def_p = doc ? csilk_json_get_string(doc, "default_provider") : NULL;
    if (def_p && def_p[0]) {
        csilk_json_add_string(out, "default_provider", def_p);
    }
    csilk_json_t*       arr = csilk_json_array();
    const csilk_json_t* provs = doc ? csilk_json_get_object(doc, "providers") : NULL;
    if (provs && csilk_json_is_object(provs)) {
        size_t pn = csilk_json_object_size(provs);
        for (size_t i = 0; i < pn; i++) {
            const char*         pk = csilk_json_object_key(provs, i);
            const csilk_json_t* pv = csilk_json_object_val(provs, i);
            if (!pk || !pv || !csilk_json_is_object(pv)) {
                continue;
            }
            const char* ak = csilk_json_get_string(pv, "api_key");
            const char* bu = csilk_json_get_string(pv, "base_url");
            const char* md = csilk_json_get_string(pv, "model");
            char        masked[64] = {0};
            mask_api_key(ak, masked, sizeof(masked));
            csilk_json_t* item = csilk_json_object();
            csilk_json_add_string(item, "provider", pk);
            csilk_json_add_string(item, "key_preview", masked);
            if (bu && bu[0]) csilk_json_add_string(item, "base_url", bu);
            if (md && md[0]) csilk_json_add_string(item, "model", md);
            csilk_json_array_append(arr, item);
        }
    }
    csilk_json_add_array(out, "providers", arr);
    csilk_json_free(doc);
    char* s = csilk_json_serialize(out, NULL);
    csilk_json_free(out);
    return s;
}
