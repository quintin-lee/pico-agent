#include "cli/coding_config_priv.h"
#include "services/ai/coding/coding_worktree.h"
#include "services/ai/coding/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

bool
pico_cfg_get_pico_home(char* out, size_t cap)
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

csilk_json_t*
pico_cfg_read_json_file(const char* path)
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

void
pico_cfg_add_extra_dir_unique(pico_coding_config_t* cfg, const char* dir)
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

int
pico_cfg_ensure_dir_recursive(const char* path)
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

int
pico_cfg_write_json_file_atomic(const char* path, const csilk_json_t* obj)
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

void
pico_cfg_canonicalize_ws(const char* workspace_root, char* out, size_t cap)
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
                        pico_cfg_add_extra_dir_unique(cfg, ds);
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
            if (!cfg->web_search) {
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
            } else if (!cfg->web_search_mode[0] ||
                       strcmp(cfg->web_search_mode, "disabled") == 0) {
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "live");
            }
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
                    pico_cfg_add_extra_dir_unique(cfg, ds);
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
    pico_cfg_apply_extra_layer(obj, cfg, restricted);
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
    out->tui_mouse_scroll = true;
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
    if (pico_cfg_get_pico_home(pico_home, sizeof(pico_home))) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/config.toml", pico_home) < (int)sizeof(path)) {
            user_toml = pico_coding_toml_parse_file(path);
        }
        if (snprintf(path, sizeof(path), "%s/config.json", pico_home) < (int)sizeof(path)) {
            user_doc = pico_cfg_read_json_file(path);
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
            ws_doc = pico_cfg_read_json_file(path);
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
        pico_cfg_canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));
        const csilk_json_t* trust_docs[3] = {user_doc, user_toml, codex_user_toml};
        const char*         tl = NULL;
        for (int ti = 0; ti < 3 && !tl; ti++) {
            tl = pico_cfg_lookup_trust_in_doc(trust_docs[ti], ws_canon);
        }
        if (!tl) {
            char main_repo[PATH_MAX];
            if (coding_worktree_resolve_verified_main_repo(ws_canon, main_repo, sizeof(main_repo))) {
                for (int ti = 0; ti < 3 && !tl; ti++) {
                    tl = pico_cfg_lookup_trust_in_doc(trust_docs[ti], main_repo);
                }
            }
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
