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
                if (eff_opts.strict && codex_user_toml && pico_cfg_validate_config_layer_strict(codex_user_toml, p_codex_user, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
            }
        }
        if (pico_home[0]) {
            if (snprintf(p_user_toml, sizeof(p_user_toml), "%s/config.toml", pico_home) < (int)sizeof(p_user_toml)) {
                user_toml = pico_coding_toml_parse_file_ex(p_user_toml, eff_opts.strict, &found, err_buf, err_cap);
                if (eff_opts.strict && found && !user_toml) { rc = -1; goto cleanup; }
                if (eff_opts.strict && user_toml && pico_cfg_validate_config_layer_strict(user_toml, p_user_toml, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
            }
            if (snprintf(p_user_doc, sizeof(p_user_doc), "%s/config.json", pico_home) < (int)sizeof(p_user_doc)) {
                user_doc = pico_cfg_read_json_file_ex(p_user_doc, eff_opts.strict, &found, err_buf, err_cap);
                if (eff_opts.strict && found && !user_doc) { rc = -1; goto cleanup; }
                if (eff_opts.strict && user_doc && pico_cfg_validate_config_layer_strict(user_doc, p_user_doc, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
            }
        }
    }

    if (workspace_root && workspace_root[0]) {
        if (snprintf(p_ws_codex, sizeof(p_ws_codex), "%s/.codex/config.toml", workspace_root) < (int)sizeof(p_ws_codex)) {
            ws_codex_toml = pico_coding_toml_parse_file_ex(p_ws_codex, eff_opts.strict, &found, err_buf, err_cap);
            if (eff_opts.strict && found && !ws_codex_toml) { rc = -1; goto cleanup; }
            if (eff_opts.strict && ws_codex_toml && pico_cfg_validate_config_layer_strict(ws_codex_toml, p_ws_codex, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
        }
        if (snprintf(p_ws_toml, sizeof(p_ws_toml), "%s/.pico-agent/config.toml", workspace_root) < (int)sizeof(p_ws_toml)) {
            ws_toml = pico_coding_toml_parse_file_ex(p_ws_toml, eff_opts.strict, &found, err_buf, err_cap);
            if (eff_opts.strict && found && !ws_toml) { rc = -1; goto cleanup; }
            if (eff_opts.strict && ws_toml && pico_cfg_validate_config_layer_strict(ws_toml, p_ws_toml, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
        }
        if (snprintf(p_ws_doc, sizeof(p_ws_doc), "%s/.pico-agent/config.json", workspace_root) < (int)sizeof(p_ws_doc)) {
            ws_doc = pico_cfg_read_json_file_ex(p_ws_doc, eff_opts.strict, &found, err_buf, err_cap);
            if (eff_opts.strict && found && !ws_doc) { rc = -1; goto cleanup; }
            if (eff_opts.strict && ws_doc && pico_cfg_validate_config_layer_strict(ws_doc, p_ws_doc, err_buf, err_cap) != 0) { rc = -1; goto cleanup; }
        }
    }

    if (codex_user_toml) {
        pico_cfg_record_active_layer(out, "user", p_codex_user);
        pico_cfg_apply_json_layer(codex_user_toml, out, false, eff_opts.ignore_rules, PICO_CFG_ORIGIN_USER);
    }
    if (user_toml) {
        pico_cfg_record_active_layer(out, "user", p_user_toml);
        pico_cfg_apply_json_layer(user_toml, out, false, eff_opts.ignore_rules, PICO_CFG_ORIGIN_USER);
    }
    if (user_doc) {
        pico_cfg_record_active_layer(out, "user", p_user_doc);
        pico_cfg_apply_json_layer(user_doc, out, false, eff_opts.ignore_rules, PICO_CFG_ORIGIN_USER);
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
        pico_cfg_record_active_layer(out, "workspace", p_ws_codex);
        pico_cfg_apply_json_layer(ws_codex_toml, out, ws_restricted, eff_opts.ignore_rules, PICO_CFG_ORIGIN_WORKSPACE);
    }
    if (ws_toml) {
        pico_cfg_record_active_layer(out, "workspace", p_ws_toml);
        pico_cfg_apply_json_layer(ws_toml, out, ws_restricted, eff_opts.ignore_rules, PICO_CFG_ORIGIN_WORKSPACE);
    }
    if (ws_doc) {
        pico_cfg_record_active_layer(out, "workspace", p_ws_doc);
        pico_cfg_apply_json_layer(ws_doc, out, ws_restricted, eff_opts.ignore_rules, PICO_CFG_ORIGIN_WORKSPACE);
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
                pico_cfg_apply_json_layer(prof, out, prestr[pi], eff_opts.ignore_rules, PICO_CFG_ORIGIN_PROFILE);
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
                        pico_cfg_load_rules_dir(out, codex_rules, false);
                    }
                }
            }
            if (pico_home[0]) {
                char home_rules[PATH_MAX];
                if (snprintf(home_rules, sizeof(home_rules), "%s/rules", pico_home) <
                    (int)sizeof(home_rules)) {
                    pico_cfg_load_rules_dir(out, home_rules, false);
                }
            }
        }
        if (workspace_root && workspace_root[0]) {
            char ws_codex_rules[PATH_MAX];
            char ws_pico_rules[PATH_MAX];
            if (snprintf(ws_codex_rules, sizeof(ws_codex_rules), "%s/.codex/rules", workspace_root) <
                (int)sizeof(ws_codex_rules)) {
                pico_cfg_load_rules_dir(out, ws_codex_rules, ws_restricted);
            }
            if (snprintf(ws_pico_rules, sizeof(ws_pico_rules), "%s/.pico-agent/rules", workspace_root) <
                (int)sizeof(ws_pico_rules)) {
                pico_cfg_load_rules_dir(out, ws_pico_rules, ws_restricted);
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
