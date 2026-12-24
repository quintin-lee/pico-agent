#include "cli/config/coding_config_priv.h"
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

static int
resolve_auth_path(char* out_path, size_t path_cap, bool create_dir, char* err_buf, size_t err_cap)
{
    char dir[PATH_MAX];
    if (!pico_cfg_get_pico_home(dir, sizeof(dir))) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "cannot resolve PICO_AGENT_HOME");
        }
        return -1;
    }
    if (create_dir && pico_cfg_ensure_dir_recursive(dir) != 0) {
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

    csilk_json_t* doc = pico_cfg_read_json_file(auth_path);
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

    int rc = pico_cfg_write_json_file_atomic(auth_path, next);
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
        csilk_json_t* doc = pico_cfg_read_json_file(auth_path);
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
            csilk_json_t* cdoc = pico_cfg_read_json_file(codex_auth);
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
    csilk_json_t* doc = pico_cfg_read_json_file(auth_path);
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
    int rc = pico_cfg_write_json_file_atomic(auth_path, next);
    csilk_json_free(next);
    return rc;
}

char*
pico_coding_auth_status_json(void)
{
    csilk_json_t* out = csilk_json_object();
    char          auth_path[PATH_MAX] = {0};
    bool          have_path = (resolve_auth_path(auth_path, sizeof(auth_path), false, NULL, 0) == 0);
    csilk_json_t* doc = have_path ? pico_cfg_read_json_file(auth_path) : NULL;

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
