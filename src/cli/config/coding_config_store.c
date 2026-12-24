#include "cli/config/coding_config_priv.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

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

const char*
pico_cfg_lookup_trust_in_doc(const csilk_json_t* doc, const char* ws_canon)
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

static const char*
lookup_trust_across_sources(const char* ws_canon)
{
    const char* level = NULL;
    char        pico_home[PATH_MAX];
    if (pico_cfg_get_pico_home(pico_home, sizeof(pico_home))) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/config.json", pico_home) < (int)sizeof(path)) {
            csilk_json_t* doc = pico_cfg_read_json_file(path);
            const char*   tl = pico_cfg_lookup_trust_in_doc(doc, ws_canon);
            if (tl) {
                level = tl;
            }
            csilk_json_free(doc);
        }
        if (!level && snprintf(path, sizeof(path), "%s/config.toml", pico_home) < (int)sizeof(path)) {
            csilk_json_t* doc = pico_coding_toml_parse_file(path);
            const char*   tl = pico_cfg_lookup_trust_in_doc(doc, ws_canon);
            if (tl) {
                level = tl;
            }
            csilk_json_free(doc);
        }
    }
    if (!level && !getenv("PICO_AGENT_HOME")) {
        const char* home = getenv("HOME");
        char        path[PATH_MAX];
        if (home && home[0] &&
            snprintf(path, sizeof(path), "%s/.codex/config.toml", home) < (int)sizeof(path)) {
            csilk_json_t* doc = pico_coding_toml_parse_file(path);
            const char*   tl = pico_cfg_lookup_trust_in_doc(doc, ws_canon);
            if (tl) {
                level = tl;
            }
            csilk_json_free(doc);
        }
    }
    return level;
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
    pico_cfg_canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));
    const char* tl = lookup_trust_across_sources(ws_canon);
    if (!tl) {
        /* Only inherit the main repository's trust status for a worktree when the worktree itself has no explicit configuration and bidirectional gitdir validation passes */
        char main_repo[PATH_MAX];
        if (coding_worktree_resolve_verified_main_repo(ws_canon, main_repo, sizeof(main_repo))) {
            tl = lookup_trust_across_sources(main_repo);
        }
    }
    if (tl) {
        level = tl;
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
        pico_cfg_canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));
        if (snprintf(out_dir, dir_cap, "%s/.pico-agent", ws_canon) >= (int)dir_cap) {
            return -1;
        }
    } else {
        if (!pico_cfg_get_pico_home(out_dir, dir_cap)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "cannot resolve PICO_AGENT_HOME");
            }
            return -1;
        }
    }
    if (pico_cfg_ensure_dir_recursive(out_dir) != 0) {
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
    pico_cfg_canonicalize_ws(workspace_root, ws_canon, sizeof(ws_canon));

    csilk_json_t* doc = pico_cfg_read_json_file(cfg_path);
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

    int rc = pico_cfg_write_json_file_atomic(cfg_path, next);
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

    csilk_json_t* doc = pico_cfg_read_json_file(cfg_path);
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

    int rc = pico_cfg_write_json_file_atomic(cfg_path, next);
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

    csilk_json_t* doc = pico_cfg_read_json_file(cfg_path);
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
    int rc = pico_cfg_write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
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
    csilk_json_t* doc = pico_cfg_read_json_file(cfg_path);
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

    int rc = pico_cfg_write_json_file_atomic(cfg_path, next);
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
        strcmp(name, "mcp_pool") != 0 && strcmp(name, "mcp_lazy_startup") != 0 &&
        strcmp(name, "auto_compact") != 0 &&
        strcmp(name, "bell") != 0 && strcmp(name, "thinking") != 0 &&
        strcmp(name, "subagents") != 0 && strcmp(name, "memories") != 0) {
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
    csilk_json_t* doc = pico_cfg_read_json_file(cfg_path);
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

    int rc = pico_cfg_write_json_file_atomic(cfg_path, next);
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
    bool   ac_bool = false;
    int    ac_int = 0;
    double ac_dbl = 0.0;
    int    ac_kind = 0; /* 1=bool, 2=int, 3=number */
    if (strcmp(key, "auto_continue") == 0) {
        if (!pico_cfg_parse_auto_continue_str(value, &ac_bool)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid auto_continue: %s", value);
            return -1;
        }
        ac_kind = 1;
    } else if (strcmp(key, "max_segments") == 0) {
        if (!pico_cfg_parse_max_segments_str(value, &ac_int)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid max_segments: %s", value);
            return -1;
        }
        ac_kind = 2;
    } else if (strcmp(key, "task_timeout_sec") == 0) {
        if (!pico_cfg_parse_task_timeout_sec_str(value, &ac_int)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid task_timeout_sec: %s", value);
            return -1;
        }
        ac_kind = 2;
    } else if (strcmp(key, "task_token_budget") == 0) {
        if (!pico_cfg_parse_task_token_budget_str(value, &ac_int)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid task_token_budget: %s", value);
            return -1;
        }
        ac_kind = 2;
    } else if (strcmp(key, "task_cost_budget_usd") == 0) {
        if (!pico_cfg_parse_task_cost_budget_usd_str(value, &ac_dbl)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid task_cost_budget_usd: %s", value);
            return -1;
        }
        ac_kind = 3;
    }
    char dir[PATH_MAX];
    char cfg_path[PATH_MAX];
    if (resolve_config_target_path(workspace, workspace_root, dir, sizeof(dir),
                                   cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
        return -1;
    }
    csilk_json_t* doc = pico_cfg_read_json_file(cfg_path);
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
    if (ac_kind == 1) {
        csilk_json_add_bool(next, key, ac_bool);
    } else if (ac_kind == 2) {
        csilk_json_add_int(next, key, ac_int);
    } else if (ac_kind == 3) {
        csilk_json_add_number(next, key, ac_dbl);
    } else {
        csilk_json_add_string(next, key, value);
    }
    int rc = pico_cfg_write_json_file_atomic(cfg_path, next);
    csilk_json_free(next);
    if (rc != 0 && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "failed to write %s", cfg_path);
    }
    return rc;
}
