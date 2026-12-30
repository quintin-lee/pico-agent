#include "cli/app_server/host/thread_host_plugins_trust_priv.h"

#include <string.h>

static const coding_plugin_hook_status_t*
find_hook_status(const coding_plugin_hook_status_t* sts, size_t n, const char* id)
{
    if (!sts || !id) return NULL;
    for (size_t i = 0; i < n; i++) {
        const char* at = strchr(sts[i].plugin_id, '@');
        size_t plen = at ? (size_t)(at - sts[i].plugin_id) : strlen(sts[i].plugin_id);
        char pidbuf[CODING_PLUGIN_HOOK_PATH_CAP];
        if (plen >= sizeof(pidbuf)) plen = sizeof(pidbuf) - 1;
        memcpy(pidbuf, sts[i].plugin_id, plen);
        pidbuf[plen] = '\0';
        if (strcmp(pidbuf, id) == 0 || strcmp(sts[i].plugin_id, id) == 0) return &sts[i];
    }
    return NULL;
}

void
th_plugins_annotate_hooks(const coding_plugin_hook_status_t* sts,
                      size_t n,
                      const char* id,
                      csilk_json_t* out)
{
    const coding_plugin_hook_status_t* st = find_hook_status(sts, n, id);
    if (!st || !out) return;
    csilk_json_add_int(out, "hookCount", (int64_t)st->hook_count);
    csilk_json_add_string(out, "hookEvents", st->events);
    csilk_json_add_bool(out, "hookTrusted", st->trusted);
    csilk_json_add_string(out, "hookHash", st->hash);
}


void
th_handle_plugins_trust(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params)
{
    const char* id = params ? csilk_json_get_string(params, "id") : NULL;
    const char* plugin = params ? csilk_json_get_string(params, "plugin") : NULL;
    const char* spec = (id && id[0]) ? id : plugin;
    if (!spec || !spec[0]) {
        th_send_error(h, id_node, -32602, "id is required");
        return;
    }
    const csilk_json_t* tn = params ? csilk_json_get(params, "trusted") : NULL;
    bool trust = true;
    if (tn) {
        if (!csilk_json_is_bool(tn)) {
            th_send_error(h, id_node, -32602, "trusted must be a boolean");
            return;
        }
        trust = csilk_json_bool_value(tn);
    }
    char err[256] = {0};
    coding_plugin_hook_status_t st;
    memset(&st, 0, sizeof(st));
    if (coding_plugin_hook_trust_plugin(h->pico_home, spec, trust, &st, err, sizeof(err)) != 0) {
        th_send_error(h, id_node, -32004, err[0] ? err : "failed to update plugin hook trust");
        return;
    }
    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", true);
    csilk_json_add_string(res, "pluginId", st.plugin_id);
    csilk_json_add_int(res, "hookCount", (int64_t)st.hook_count);
    csilk_json_add_string(res, "hookEvents", st.events);
    csilk_json_add_bool(res, "hookTrusted", st.trusted);
    csilk_json_add_string(res, "hookHash", st.hash);
    th_send_result(h, id_node, res);
}
