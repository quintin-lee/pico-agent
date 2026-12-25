#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp_pool_priv.h"

#include <limits.h>
#include <openssl/crypto.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static atomic_bool                 s_mcp_lazy_startup = false;
static pthread_mutex_t             s_status_lock = PTHREAD_MUTEX_INITIALIZER;
static coding_local_mcp_status_t   s_statuses[LOCAL_MCP_MAX_SERVERS];
static size_t                      s_status_count = 0;
static pthread_mutex_t             s_elicit_lock = PTHREAD_MUTEX_INITIALIZER;
static coding_mcp_elicitation_cb_t s_elicit_cb = NULL;
static void*                       s_elicit_udata = NULL;
static char                        s_elicit_ws[PATH_MAX];

void
coding_local_mcp_set_lazy_startup(bool enabled)
{
    atomic_store(&s_mcp_lazy_startup, enabled);
}

bool
coding_local_mcp_is_lazy_startup(void)
{
    return atomic_load(&s_mcp_lazy_startup);
}

void
coding_local_mcp_set_elicitation_handler(coding_mcp_elicitation_cb_t cb, void* user_data)
{
    pthread_mutex_lock(&s_elicit_lock);
    s_elicit_cb = cb;
    s_elicit_udata = user_data;
    pthread_mutex_unlock(&s_elicit_lock);
}

int
coding_lmcp_elicitation_bridge(const char* server_name,
                               const char* params_json,
                               char*       out_response_json,
                               size_t      out_cap,
                               void*       user_data)
{
    (void)user_data;
    if (!out_response_json || out_cap == 0) {
        return -1;
    }
    out_response_json[0] = '\0';

    char ws_copy[PATH_MAX];
    pthread_mutex_lock(&s_elicit_lock);
    snprintf(ws_copy, sizeof(ws_copy), "%s", s_elicit_ws);
    coding_mcp_elicitation_cb_t cb = s_elicit_cb;
    void*                       ud = s_elicit_udata;
    pthread_mutex_unlock(&s_elicit_lock);

    csilk_json_t*       p = (params_json && params_json[0]) ? csilk_json_parse(params_json) : NULL;
    const char*         msg = p ? csilk_json_get_string(p, "message") : NULL;
    const csilk_json_t* sch = p ? csilk_json_get(p, "requestedSchema") : NULL;
    char*               sch_str = sch ? csilk_json_serialize(sch, NULL) : NULL;

    char*                       hook_content = NULL;
    coding_hook_elicit_action_t hact = coding_hooks_run_elicitation(
        ws_copy, server_name, msg ? msg : "", sch_str, &hook_content);
    free(sch_str);
    csilk_json_free(p);

    if (hact == CODING_HOOK_ELICIT_ACCEPT) {
        csilk_json_t* r = csilk_json_object();
        csilk_json_add_string(r, "action", "accept");
        if (hook_content && hook_content[0]) {
            csilk_json_t* cobj = csilk_json_parse(hook_content);
            if (cobj) {
                csilk_json_add_object(r, "content", cobj);
            }
        }
        char* s = csilk_json_serialize(r, NULL);
        csilk_json_free(r);
        free(hook_content);
        if (s) {
            snprintf(out_response_json, out_cap, "%s", s);
            free(s);
            return 0;
        }
        return -1;
    }
    free(hook_content);
    if (hact == CODING_HOOK_ELICIT_DECLINE) {
        snprintf(out_response_json, out_cap, "{\"action\":\"decline\"}");
        return 0;
    }
    if (hact == CODING_HOOK_ELICIT_CANCEL) {
        snprintf(out_response_json, out_cap, "{\"action\":\"cancel\"}");
        return 0;
    }
    if (cb) {
        return cb(server_name, params_json, out_response_json, out_cap, ud);
    }
    snprintf(out_response_json, out_cap, "{\"action\":\"decline\"}");
    return 0;
}

void
coding_lmcp_attach_client_hooks(mf_mcp_client_t*       client,
                                const mf_mcp_server_t* srv,
                                const char*            workspace_root)
{
    if (!client) {
        return;
    }
    if (workspace_root && workspace_root[0]) {
        pthread_mutex_lock(&s_elicit_lock);
        snprintf(s_elicit_ws, sizeof(s_elicit_ws), "%s", workspace_root);
        pthread_mutex_unlock(&s_elicit_lock);
    }
    mf_mcp_client_set_elicitation_handler(client, coding_lmcp_elicitation_bridge, NULL);
    if (srv && srv->transport == MCP_TRANSPORT_HTTP) {
        bool has_auth = (srv->secret_ref[0] != '\0') ||
                        (srv->headers_json[0] &&
                         strcasestr(srv->headers_json, "\"authorization\"") != NULL);
        if (!has_auth) {
            char tok[1024] = {0};
            if (coding_local_mcp_oauth_get_bearer(srv->name, tok, sizeof(tok)) == 0 && tok[0]) {
                mf_mcp_client_set_oauth_bearer(client, tok);
            }
            OPENSSL_cleanse(tok, sizeof(tok));
        }
    }
}

void
coding_lmcp_status_update(const mf_mcp_server_t* srv,
                          bool                   lazy,
                          const char*            startup_state,
                          const char*            auth_status,
                          size_t                 tool_count,
                          size_t                 resource_count,
                          const char*            last_error,
                          long                   duration_ms)
{
    if (!srv || !srv->name[0]) {
        return;
    }
    pthread_mutex_lock(&s_status_lock);
    size_t idx = SIZE_MAX;
    for (size_t i = 0; i < s_status_count; i++) {
        if (strcmp(s_statuses[i].name, srv->name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == SIZE_MAX && s_status_count < LOCAL_MCP_MAX_SERVERS) {
        idx = s_status_count++;
        memset(&s_statuses[idx], 0, sizeof(s_statuses[idx]));
        snprintf(s_statuses[idx].name, sizeof(s_statuses[idx].name), "%s", srv->name);
    }
    if (idx != SIZE_MAX) {
        coding_local_mcp_status_t* st = &s_statuses[idx];
        snprintf(st->transport,
                 sizeof(st->transport),
                 "%s",
                 srv->transport == MCP_TRANSPORT_HTTP ? "http" : "stdio");
        st->enabled = srv->enabled;
        st->lazy_startup = lazy;
        if (startup_state) {
            snprintf(st->startup_state, sizeof(st->startup_state), "%s", startup_state);
        }
        if (auth_status) {
            snprintf(st->auth_status, sizeof(st->auth_status), "%s", auth_status);
        }
        st->tool_count = tool_count;
        st->resource_count = resource_count;
        snprintf(st->last_error, sizeof(st->last_error), "%s", last_error ? last_error : "");
        st->last_duration_ms = duration_ms;
    }
    pthread_mutex_unlock(&s_status_lock);
}

const char*
coding_lmcp_pool_priv_detect_auth_status(const mf_mcp_server_t* srv)
{
    if (!srv || srv->transport != MCP_TRANSPORT_HTTP) {
        return "unsupported";
    }
    if (srv->headers_json[0] && strcasestr(srv->headers_json, "\"authorization\"") != NULL) {
        return "bearer_token";
    }
    if (coding_local_mcp_oauth_has_token(srv->name)) {
        return "oauth";
    }
    return "not_logged_in";
}

size_t
coding_local_mcp_get_status_list(const char*                workspace_root,
                                 coding_local_mcp_status_t* out,
                                 size_t                     max_items)
{
    if (!out || max_items == 0) {
        return 0;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    size_t n = 0;
    pthread_mutex_lock(&s_status_lock);
    for (size_t i = 0; i < cfg.count && n < max_items; i++) {
        const mf_mcp_server_t*     srv = &cfg.servers[i];
        bool                       lazy = cfg.extras[i].lazy_startup || coding_local_mcp_is_lazy_startup();
        coding_local_mcp_status_t* found = NULL;
        for (size_t j = 0; j < s_status_count; j++) {
            if (strcmp(s_statuses[j].name, srv->name) == 0) {
                found = &s_statuses[j];
                break;
            }
        }
        if (found) {
            out[n] = *found;
            out[n].enabled = srv->enabled;
            out[n].lazy_startup = lazy;
            if (strcmp(out[n].auth_status, "oauth_required") != 0) {
                snprintf(out[n].auth_status,
                         sizeof(out[n].auth_status),
                         "%s",
                         coding_lmcp_pool_priv_detect_auth_status(srv));
            }
        } else {
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].name, sizeof(out[n].name), "%s", srv->name);
            snprintf(out[n].transport,
                     sizeof(out[n].transport),
                     "%s",
                     srv->transport == MCP_TRANSPORT_HTTP ? "http" : "stdio");
            out[n].enabled = srv->enabled;
            out[n].lazy_startup = lazy;
            snprintf(out[n].startup_state,
                     sizeof(out[n].startup_state),
                     "%s",
                     srv->enabled ? "idle" : "disabled");
            snprintf(out[n].auth_status,
                     sizeof(out[n].auth_status),
                     "%s",
                     coding_lmcp_pool_priv_detect_auth_status(srv));
        }
        n++;
    }
    pthread_mutex_unlock(&s_status_lock);
    return n;
}
