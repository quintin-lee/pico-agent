#include "cli/config/coding_config_priv.h"
#include "cli/config/coding_config_store_priv.h"
#include "services/ai/coding/worktree/coding_worktree.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

int
coding_config_store_priv_resolve_target_path(bool        workspace,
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
    if (coding_config_store_priv_resolve_target_path(
            false, NULL, dir, sizeof(dir), cfg_path, sizeof(cfg_path), err_buf, err_cap) != 0) {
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
