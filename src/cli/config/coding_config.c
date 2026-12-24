#include "cli/config/coding_config_priv.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t               s_load_opts_lock = PTHREAD_MUTEX_INITIALIZER;
static pico_coding_config_load_opts_t s_default_load_opts;

void
pico_coding_config_set_default_load_opts(const pico_coding_config_load_opts_t* opts)
{
    pthread_mutex_lock(&s_load_opts_lock);
    if (opts) {
        s_default_load_opts = *opts;
    } else {
        memset(&s_default_load_opts, 0, sizeof(s_default_load_opts));
    }
    pthread_mutex_unlock(&s_load_opts_lock);
}

void
pico_coding_config_get_default_load_opts(pico_coding_config_load_opts_t* out)
{
    if (!out) {
        return;
    }
    pthread_mutex_lock(&s_load_opts_lock);
    *out = s_default_load_opts;
    pthread_mutex_unlock(&s_load_opts_lock);
}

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

static csilk_json_t*
pico_cfg_read_json_file_ex(const char* path,
                           bool        strict,
                           bool*       out_found,
                           char*       err_buf,
                           size_t      err_cap)
{
    if (out_found) {
        *out_found = false;
    }
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!path || !path[0]) {
        return NULL;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno != ENOENT && strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to stat JSON config %s: %s", path, strerror(errno));
        }
        return NULL;
    }
    if (out_found) {
        *out_found = true;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 1024 * 1024) {
        if (strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid JSON config file: %s", path);
        }
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        if (strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to open JSON config %s: %s", path, strerror(errno));
        }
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
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        if (strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid JSON syntax in config %s", path);
        }
        return NULL;
    }
    return doc;
}

csilk_json_t*
pico_cfg_read_json_file(const char* path)
{
    return pico_cfg_read_json_file_ex(path, false, NULL, NULL, 0);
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

static bool
is_known_config_key(const char* k)
{
    static const char* const k_allowed[] = {
        "provider", "model_provider", "model", "reasoning_effort", "model_reasoning_effort",
        "effort", "service_tier", "fast_mode", "model_reasoning_summary", "reasoning_summary",
        "sandbox_mode", "sandbox", "approval_policy", "approval", "max_turns",
        "context_window", "model_context_window", "thinking", "enable_thinking",
        "hide_agent_reasoning", "web_search", "web_search_mode", "auto_compact_pct",
        "bell", "tui", "tui_mouse_scroll", "tui_alt_screen", "tui_theme",
        "sandbox_network_access", "sandbox_workspace_write", "project_doc_max_bytes",
        "project_doc_fallback_filenames", "model_verbosity", "history",
        "history_persistence", "notify", "shell_environment_policy", "env_policy",
        "personality", "developer_instructions", "model_instructions_file",
        "hooks", "features", "subagents", "agents", "memories", "otel",
        "profile", "projects", "profiles", "mcp_servers", "mcpServers",
        "add_dirs", "writable_roots", "exec_policy", NULL
    };
    if (!k) {
        return false;
    }
    for (int i = 0; k_allowed[i]; i++) {
        if (strcmp(k, k_allowed[i]) == 0) {
            return true;
        }
    }
    return false;
}

static int
validate_config_layer_strict(const csilk_json_t* obj,
                             const char*         src_path,
                             char*               err_buf,
                             size_t              err_cap)
{
    if (!obj || !csilk_json_is_object(obj)) {
        return 0;
    }
    size_t n = csilk_json_object_size(obj);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(obj, i);
        if (!is_known_config_key(k)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf,
                         err_cap,
                         "unknown config key '%s' in %s",
                         k ? k : "",
                         src_path ? src_path : "<config>");
            }
            return -1;
        }
    }
    const char* sb = csilk_json_get_string(obj, "sandbox_mode");
    if (!sb || !sb[0]) sb = csilk_json_get_string(obj, "sandbox");
    if (sb && sb[0] &&
        strcasecmp(sb, "read-only") != 0 && strcasecmp(sb, "workspace-write") != 0 &&
        strcasecmp(sb, "danger-full-access") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid sandbox_mode '%s' in %s", sb, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* ap = csilk_json_get_string(obj, "approval_policy");
    if (!ap || !ap[0]) ap = csilk_json_get_string(obj, "approval");
    if (ap && ap[0] &&
        strcasecmp(ap, "on-request") != 0 && strcasecmp(ap, "on-failure") != 0 &&
        strcasecmp(ap, "never") != 0 && strcasecmp(ap, "untrusted") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid approval_policy '%s' in %s", ap, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const csilk_json_t* mt = csilk_json_get(obj, "max_turns");
    if (mt && (!csilk_json_is_number(mt) || csilk_json_as_int64(mt, 0) <= 0 ||
               csilk_json_as_int64(mt, 0) > AI_CODING_MAX_TURNS_LIMIT)) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid max_turns in %s", src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* re = csilk_json_get_string(obj, "reasoning_effort");
    if (!re || !re[0]) re = csilk_json_get_string(obj, "model_reasoning_effort");
    if (!re || !re[0]) re = csilk_json_get_string(obj, "effort");
    if (re && re[0] &&
        strcasecmp(re, "auto") != 0 && strcasecmp(re, "minimal") != 0 &&
        strcasecmp(re, "low") != 0 && strcasecmp(re, "medium") != 0 &&
        strcasecmp(re, "high") != 0 && strcasecmp(re, "xhigh") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid reasoning_effort '%s' in %s", re, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* stier = csilk_json_get_string(obj, "service_tier");
    if (stier && stier[0] &&
        strcasecmp(stier, "auto") != 0 && strcasecmp(stier, "default") != 0 &&
        strcasecmp(stier, "fast") != 0 && strcasecmp(stier, "priority") != 0 &&
        strcasecmp(stier, "flex") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid service_tier '%s' in %s", stier, src_path ? src_path : "<config>");
        }
        return -1;
    }
    const char* rsum = csilk_json_get_string(obj, "model_reasoning_summary");
    if (!rsum || !rsum[0]) rsum = csilk_json_get_string(obj, "reasoning_summary");
    if (rsum && rsum[0] &&
        strcasecmp(rsum, "auto") != 0 && strcasecmp(rsum, "concise") != 0 &&
        strcasecmp(rsum, "detailed") != 0 && strcasecmp(rsum, "none") != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid model_reasoning_summary '%s' in %s", rsum, src_path ? src_path : "<config>");
        }
        return -1;
    }
    return 0;
}

static void
record_active_layer(pico_coding_config_t* cfg, const char* type, const char* path)
{
    if (!cfg || !path || !path[0]) {
        return;
    }
    for (size_t i = 0; i < cfg->active_layer_count; i++) {
        if (strcmp(cfg->active_layer_paths[i], path) == 0) {
            return;
        }
    }
    if (cfg->active_layer_count < AI_MAX_CFG_LAYERS) {
        size_t idx = cfg->active_layer_count++;
        snprintf(cfg->active_layer_types[idx],
                 sizeof(cfg->active_layer_types[idx]),
                 "%s",
                 type ? type : "user");
        snprintf(cfg->active_layer_paths[idx],
                 sizeof(cfg->active_layer_paths[idx]),
                 "%s",
                 path);
    }
}

static void
apply_json_layer_ex(const csilk_json_t*   obj,
                    pico_coding_config_t* cfg,
                    bool                  restricted,
                    bool                  ignore_rules,
                    pico_cfg_origin_t     origin)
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
        cfg->origin_provider = origin;
    }
    s = csilk_json_get_string(obj, "model");
    if (s && s[0]) {
        snprintf(cfg->model, sizeof(cfg->model), "%s", s);
        cfg->origin_model = origin;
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
        cfg->origin_reasoning_effort = origin;
    }
    s = csilk_json_get_string(obj, "service_tier");
    if (s && s[0]) {
        if (strcasecmp(s, "auto") == 0 || strcasecmp(s, "default") == 0) {
            cfg->service_tier[0] = '\0';
        } else if (strcasecmp(s, "fast") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "fast");
        } else if (strcasecmp(s, "priority") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "priority");
        } else if (strcasecmp(s, "flex") == 0) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "flex");
        }
        cfg->origin_service_tier = origin;
    }
    const csilk_json_t* fm = csilk_json_get(obj, "fast_mode");
    if (fm && csilk_json_is_bool(fm)) {
        if (csilk_json_bool_value(fm)) {
            snprintf(cfg->service_tier, sizeof(cfg->service_tier), "fast");
        } else {
            cfg->service_tier[0] = '\0';
        }
        cfg->origin_service_tier = origin;
    }
    s = csilk_json_get_string(obj, "model_reasoning_summary");
    if (!s || !s[0]) {
        s = csilk_json_get_string(obj, "reasoning_summary");
    }
    if (s && s[0]) {
        if (strcasecmp(s, "auto") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "auto");
        } else if (strcasecmp(s, "concise") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "concise");
        } else if (strcasecmp(s, "detailed") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "detailed");
        } else if (strcasecmp(s, "none") == 0) {
            snprintf(cfg->model_reasoning_summary, sizeof(cfg->model_reasoning_summary), "none");
        }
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
            cfg->origin_sandbox = origin;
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
            cfg->origin_approval = origin;
        }
    }
    const csilk_json_t* mt = csilk_json_get(obj, "max_turns");
    if (mt && csilk_json_is_number(mt)) {
        int v = (int)csilk_json_as_int64(mt, 0);
        if (v > 0 && v <= AI_CODING_MAX_TURNS_LIMIT) {
            cfg->max_turns = v;
            cfg->origin_max_turns = origin;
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
            cfg->origin_web_search = origin;
        } else if (csilk_json_is_string(ws)) {
            const char* wms = csilk_json_string_value(ws);
            if (wms && (strcasecmp(wms, "live") == 0 || strcasecmp(wms, "cached") == 0)) {
                cfg->has_web_search = true;
                cfg->web_search = true;
                snprintf(cfg->web_search_mode,
                         sizeof(cfg->web_search_mode),
                         "%s",
                         strcasecmp(wms, "cached") == 0 ? "cached" : "live");
                cfg->origin_web_search = origin;
            } else if (wms && (strcasecmp(wms, "disabled") == 0 || strcasecmp(wms, "off") == 0 ||
                               strcasecmp(wms, "false") == 0)) {
                cfg->has_web_search = true;
                cfg->web_search = false;
                snprintf(cfg->web_search_mode, sizeof(cfg->web_search_mode), "disabled");
                cfg->origin_web_search = origin;
            }
        }
    }
    const csilk_json_t* tui_obj = csilk_json_get_object(obj, "tui");
    if (tui_obj && csilk_json_is_object(tui_obj)) {
        const csilk_json_t* tv = csilk_json_get(tui_obj, "mouse_scroll");
        if (tv && csilk_json_is_bool(tv)) {
            cfg->tui_mouse_scroll = csilk_json_bool_value(tv);
        }
        const csilk_json_t* tas = csilk_json_get(tui_obj, "alt_screen");
        if (tas && csilk_json_is_bool(tas)) {
            cfg->has_tui_alt_screen = true;
            cfg->tui_alt_screen = csilk_json_bool_value(tas);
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
    const csilk_json_t* tas_top = csilk_json_get(obj, "tui_alt_screen");
    if (tas_top && csilk_json_is_bool(tas_top)) {
        cfg->has_tui_alt_screen = true;
        cfg->tui_alt_screen = csilk_json_bool_value(tas_top);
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
            cfg->origin_sandbox_network = origin;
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
                cfg->origin_sandbox_network = origin;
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
        cfg->origin_personality = origin;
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
            static const char* const k_ev_snake[13] = {
                "pre_tool_use", "post_tool_use", "stop", "pre_compact", "post_compact",
                "session_start", "session_end", "user_prompt_submit",
                "subagent_start", "subagent_stop", "permission_request",
                "notification", "elicitation"};
            static const char* const k_ev_pascal[13] = {
                "PreToolUse", "PostToolUse", "Stop", "PreCompact", "PostCompact",
                "SessionStart", "SessionEnd", "UserPromptSubmit",
                "SubagentStart", "SubagentStop", "PermissionRequest",
                "Notification", "Elicitation"};
            for (int e = 0; e < 13; e++) {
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
                } else if (e == 6) {
                    dst = cfg->hooks.session_end;
                    dst_cnt = &cfg->hooks.session_end_count;
                } else if (e == 7) {
                    dst = cfg->hooks.user_prompt_submit;
                    dst_cnt = &cfg->hooks.user_prompt_submit_count;
                } else if (e == 8) {
                    dst = cfg->hooks.subagent_start;
                    dst_m = cfg->hooks.subagent_start_matchers;
                    dst_cnt = &cfg->hooks.subagent_start_count;
                } else if (e == 9) {
                    dst = cfg->hooks.subagent_stop;
                    dst_m = cfg->hooks.subagent_stop_matchers;
                    dst_cnt = &cfg->hooks.subagent_stop_count;
                } else if (e == 10) {
                    dst = cfg->hooks.permission_request;
                    dst_m = cfg->hooks.permission_request_matchers;
                    dst_cnt = &cfg->hooks.permission_request_count;
                } else if (e == 11) {
                    dst = cfg->hooks.notification;
                    dst_m = cfg->hooks.notification_matchers;
                    dst_cnt = &cfg->hooks.notification_count;
                } else {
                    dst = cfg->hooks.elicitation;
                    dst_m = cfg->hooks.elicitation_matchers;
                    dst_cnt = &cfg->hooks.elicitation_count;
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
            cfg->origin_web_search = origin;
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
        fv = csilk_json_get(feats, "mcp_lazy_startup");
        if (fv && csilk_json_is_bool(fv)) {
            cfg->has_mcp_lazy_startup = true;
            cfg->mcp_lazy_startup = csilk_json_bool_value(fv);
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
        sv = csilk_json_get(cur_sa, "job_max_runtime_seconds");
        if (sv && csilk_json_is_number(sv)) {
            int v = (int)csilk_json_int_value(sv);
            if (v >= 10 && v <= 3600) {
                cfg->subagent_job_max_runtime_sec = v;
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

    const csilk_json_t* rules = ignore_rules ? NULL : csilk_json_get_array(obj, "exec_policy");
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

int
pico_coding_config_load_ex(const char*                           workspace_root,
                           const char*                           profile_override,
                           const pico_coding_config_load_opts_t* opts,
                           pico_coding_config_t*                 out,
                           char*                                 err_buf,
                           size_t                                err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!out) {
        return -1;
    }
    pico_coding_config_load_opts_t eff_opts;
    if (opts) {
        eff_opts = *opts;
    } else {
        pico_coding_config_get_default_load_opts(&eff_opts);
    }

    memset(out, 0, sizeof(*out));
    out->tui_mouse_scroll = true;
    out->tui_alt_screen = true;
    snprintf(out->workspace_trust_level, sizeof(out->workspace_trust_level), "unset");

    csilk_json_t* codex_user_toml = NULL;
    csilk_json_t* user_toml = NULL;
    csilk_json_t* user_doc = NULL;
    csilk_json_t* ws_codex_toml = NULL;
    csilk_json_t* ws_toml = NULL;
    csilk_json_t* ws_doc = NULL;
    char          p_codex_user[PATH_MAX] = {0};
    char          p_user_toml[PATH_MAX] = {0};
    char          p_user_doc[PATH_MAX] = {0};
    char          p_ws_codex[PATH_MAX] = {0};
    char          p_ws_toml[PATH_MAX] = {0};
    char          p_ws_doc[PATH_MAX] = {0};
    bool          found = false;
    int           rc = 0;

    char pico_home[PATH_MAX] = {0};
    (void)pico_cfg_get_pico_home(pico_home, sizeof(pico_home));

    if (!eff_opts.ignore_user_config) {
        if (!getenv("PICO_AGENT_HOME")) {
            const char* home = getenv("HOME");
            if (home && home[0] &&
                snprintf(p_codex_user, sizeof(p_codex_user), "%s/.codex/config.toml", home) < (int)sizeof(p_codex_user)) {
                codex_user_toml = pico_coding_toml_parse_file_ex(p_codex_user, eff_opts.strict, &found, err_buf, err_cap);
                if (eff_opts.strict && found && !codex_user_toml) { rc = -1; goto cleanup; }
                if (eff_opts.strict && codex_user_toml && validate_config_layer_strict(codex_user_toml, p_codex_user, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
            }
        }
        if (pico_home[0]) {
            if (snprintf(p_user_toml, sizeof(p_user_toml), "%s/config.toml", pico_home) < (int)sizeof(p_user_toml)) {
                user_toml = pico_coding_toml_parse_file_ex(p_user_toml, eff_opts.strict, &found, err_buf, err_cap);
                if (eff_opts.strict && found && !user_toml) { rc = -1; goto cleanup; }
                if (eff_opts.strict && user_toml && validate_config_layer_strict(user_toml, p_user_toml, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
            }
            if (snprintf(p_user_doc, sizeof(p_user_doc), "%s/config.json", pico_home) < (int)sizeof(p_user_doc)) {
                user_doc = pico_cfg_read_json_file_ex(p_user_doc, eff_opts.strict, &found, err_buf, err_cap);
                if (eff_opts.strict && found && !user_doc) { rc = -1; goto cleanup; }
                if (eff_opts.strict && user_doc && validate_config_layer_strict(user_doc, p_user_doc, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
            }
        }
    }

    if (workspace_root && workspace_root[0]) {
        if (snprintf(p_ws_codex, sizeof(p_ws_codex), "%s/.codex/config.toml", workspace_root) < (int)sizeof(p_ws_codex)) {
            ws_codex_toml = pico_coding_toml_parse_file_ex(p_ws_codex, eff_opts.strict, &found, err_buf, err_cap);
            if (eff_opts.strict && found && !ws_codex_toml) { rc = -1; goto cleanup; }
            if (eff_opts.strict && ws_codex_toml && validate_config_layer_strict(ws_codex_toml, p_ws_codex, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
        }
        if (snprintf(p_ws_toml, sizeof(p_ws_toml), "%s/.pico-agent/config.toml", workspace_root) < (int)sizeof(p_ws_toml)) {
            ws_toml = pico_coding_toml_parse_file_ex(p_ws_toml, eff_opts.strict, &found, err_buf, err_cap);
            if (eff_opts.strict && found && !ws_toml) { rc = -1; goto cleanup; }
            if (eff_opts.strict && ws_toml && validate_config_layer_strict(ws_toml, p_ws_toml, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
        }
        if (snprintf(p_ws_doc, sizeof(p_ws_doc), "%s/.pico-agent/config.json", workspace_root) < (int)sizeof(p_ws_doc)) {
            ws_doc = pico_cfg_read_json_file_ex(p_ws_doc, eff_opts.strict, &found, err_buf, err_cap);
            if (eff_opts.strict && found && !ws_doc) { rc = -1; goto cleanup; }
            if (eff_opts.strict && ws_doc && validate_config_layer_strict(ws_doc, p_ws_doc, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
        }
    }

    if (codex_user_toml) {
        record_active_layer(out, "user", p_codex_user);
        apply_json_layer_ex(codex_user_toml, out, false, eff_opts.ignore_rules, PICO_CFG_ORIGIN_USER);
    }
    if (user_toml) {
        record_active_layer(out, "user", p_user_toml);
        apply_json_layer_ex(user_toml, out, false, eff_opts.ignore_rules, PICO_CFG_ORIGIN_USER);
    }
    if (user_doc) {
        record_active_layer(out, "user", p_user_doc);
        apply_json_layer_ex(user_doc, out, false, eff_opts.ignore_rules, PICO_CFG_ORIGIN_USER);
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
        record_active_layer(out, "workspace", p_ws_codex);
        apply_json_layer_ex(ws_codex_toml, out, ws_restricted, eff_opts.ignore_rules, PICO_CFG_ORIGIN_WORKSPACE);
    }
    if (ws_toml) {
        record_active_layer(out, "workspace", p_ws_toml);
        apply_json_layer_ex(ws_toml, out, ws_restricted, eff_opts.ignore_rules, PICO_CFG_ORIGIN_WORKSPACE);
    }
    if (ws_doc) {
        record_active_layer(out, "workspace", p_ws_doc);
        apply_json_layer_ex(ws_doc, out, ws_restricted, eff_opts.ignore_rules, PICO_CFG_ORIGIN_WORKSPACE);
    }

    const char* active_profile =
        (profile_override && profile_override[0]) ? profile_override : out->profile;
    if (active_profile && active_profile[0]) {
        snprintf(out->profile, sizeof(out->profile), "%s", active_profile);
        csilk_json_t* pdocs[6] = {
            codex_user_toml, user_toml, user_doc, ws_codex_toml, ws_toml, ws_doc};
        bool prestr[6] = {false, false, false, ws_restricted, ws_restricted, ws_restricted};
        for (int pi = 0; pi < 6; pi++) {
            if (!pdocs[pi]) {
                continue;
            }
            const csilk_json_t* profiles = csilk_json_get_object(pdocs[pi], "profiles");
            const csilk_json_t* prof =
                profiles ? csilk_json_get_object(profiles, active_profile) : NULL;
            if (prof) {
                apply_json_layer_ex(prof, out, prestr[pi], eff_opts.ignore_rules, PICO_CFG_ORIGIN_PROFILE);
            }
        }
    }

    /* Load Codex-style Starlark-subset .rules files */
    if (!eff_opts.ignore_rules) {
        if (!eff_opts.ignore_user_config) {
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
    }

    {
        pico_config_requirements_t* reqs =
            (pico_config_requirements_t*)calloc(1, sizeof(*reqs));
        if (reqs) {
            if (pico_coding_requirements_load(reqs, eff_opts.strict, err_buf, err_cap) != 0) {
                rc = -1;
                free(reqs);
                goto cleanup;
            }
            if (reqs->loaded) {
                if (pico_coding_requirements_enforce_config(
                        reqs, out, eff_opts.strict, err_buf, err_cap) != 0) {
                    rc = -1;
                }
            }
            free(reqs);
        }
    }

cleanup:
    csilk_json_free(codex_user_toml);
    csilk_json_free(user_toml);
    csilk_json_free(user_doc);
    csilk_json_free(ws_codex_toml);
    csilk_json_free(ws_toml);
    csilk_json_free(ws_doc);
    return rc;
}

void
pico_coding_config_load(const char*           workspace_root,
                        const char*           profile_override,
                        pico_coding_config_t* out)
{
    (void)pico_coding_config_load_ex(workspace_root, profile_override, NULL, out, NULL, 0);
}
