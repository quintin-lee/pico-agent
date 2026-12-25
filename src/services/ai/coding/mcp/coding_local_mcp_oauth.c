#include "services/ai/coding/mcp/coding_local_mcp_oauth_priv.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void
base64url_encode(const unsigned char* in, size_t len, char* out, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t            pos = 0;
    for (size_t i = 0; i < len && pos + 4 < cap; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        if (i + 1 < len) {
            v |= (unsigned)in[i + 1] << 8;
        }
        if (i + 2 < len) {
            v |= (unsigned)in[i + 2];
        }
        out[pos++] = tbl[(v >> 18) & 63];
        out[pos++] = tbl[(v >> 12) & 63];
        if (i + 1 < len) {
            out[pos++] = tbl[(v >> 6) & 63];
        }
        if (i + 2 < len) {
            out[pos++] = tbl[v & 63];
        }
    }
    out[pos] = '\0';
}

static void
extract_origin(const char* url, char* out, size_t cap)
{
    out[0] = '\0';
    if (!url || !url[0]) {
        return;
    }
    const char* scheme = strstr(url, "://");
    if (!scheme) {
        return;
    }
    const char* path = strchr(scheme + 3, '/');
    size_t      len = path ? (size_t)(path - url) : strlen(url);
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(out, url, len);
    out[len] = '\0';
}

static bool
discover_endpoints(const mf_mcp_server_t*     srv,
                   const coding_lmcp_extra_t* ext,
                   char*                      auth_url,
                   size_t                     auth_cap,
                   char*                      tok_url,
                   size_t                     tok_cap,
                   char*                      reg_url,
                   size_t                     reg_cap)
{
    auth_url[0] = '\0';
    tok_url[0] = '\0';
    reg_url[0] = '\0';
    if (ext && ext->oauth_authorization_url[0] && ext->oauth_token_url[0]) {
        snprintf(auth_url, auth_cap, "%s", ext->oauth_authorization_url);
        snprintf(tok_url, tok_cap, "%s", ext->oauth_token_url);
        return true;
    }
    char origin[512];
    extract_origin(srv->url, origin, sizeof(origin));
    if (!origin[0]) {
        return false;
    }
    char as_origin[512];
    snprintf(as_origin, sizeof(as_origin), "%s", origin);

    /* RFC 9728 Protected Resource Metadata */
    char prm_url[600];
    snprintf(prm_url, sizeof(prm_url), "%s/.well-known/oauth-protected-resource", origin);
    long  code = 0;
    char* raw = coding_lmcp_oauth_priv_http_req(prm_url, NULL, NULL, &code);
    if (raw && code >= 200 && code < 300) {
        csilk_json_t*       j = csilk_json_parse(raw);
        const csilk_json_t* as_arr = j ? csilk_json_get_array(j, "authorization_servers") : NULL;
        if (as_arr && csilk_json_array_size(as_arr) > 0) {
            const char* a0 = csilk_json_string_value(csilk_json_array_get(as_arr, 0));
            if (a0 && a0[0]) {
                snprintf(as_origin, sizeof(as_origin), "%s", a0);
            }
        }
        csilk_json_free(j);
    }
    free(raw);

    /* RFC 8414 Authorization Server Metadata */
    size_t alen = strlen(as_origin);
    while (alen > 0 && as_origin[alen - 1] == '/') {
        as_origin[--alen] = '\0';
    }
    char asm_url[600];
    snprintf(asm_url, sizeof(asm_url), "%s/.well-known/oauth-authorization-server", as_origin);
    raw = coding_lmcp_oauth_priv_http_req(asm_url, NULL, NULL, &code);
    if (raw && code >= 200 && code < 300) {
        csilk_json_t* j = csilk_json_parse(raw);
        if (j && csilk_json_is_object(j)) {
            const char* ae = csilk_json_get_string(j, "authorization_endpoint");
            const char* te = csilk_json_get_string(j, "token_endpoint");
            const char* re = csilk_json_get_string(j, "registration_endpoint");
            if (ae && ae[0]) {
                snprintf(auth_url, auth_cap, "%s", ae);
            }
            if (te && te[0]) {
                snprintf(tok_url, tok_cap, "%s", te);
            }
            if (re && re[0]) {
                snprintf(reg_url, reg_cap, "%s", re);
            }
        }
        csilk_json_free(j);
    }
    free(raw);
    return auth_url[0] != '\0' && tok_url[0] != '\0';
}

int
coding_local_mcp_oauth_start_login(const char*                  workspace_root,
                                   const char*                  server_name,
                                   const char*                  scopes_override,
                                   const char*                  client_registration,
                                   char*                        out_auth_url,
                                   size_t                       url_cap,
                                   char*                        out_login_id,
                                   size_t                       login_cap,
                                   coding_mcp_oauth_pending_t** out_pending,
                                   char*                        err_buf,
                                   size_t                       err_cap)
{
    if (out_pending) {
        *out_pending = NULL;
    }
    if (!server_name || !server_name[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server name is required");
        }
        return -1;
    }
    coding_lmcp_cfg_t cfg;
    coding_lmcp_load_all_servers(workspace_root, &cfg);
    const mf_mcp_server_t* srv = coding_lmcp_find_server_by_name(&cfg, server_name);
    if (!srv || srv->transport != MCP_TRANSPORT_HTTP) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "HTTP MCP server '%s' not found", server_name);
        }
        return -1;
    }
    size_t                     idx = (size_t)(srv - cfg.servers);
    const coding_lmcp_extra_t* ext = &cfg.extras[idx];

    char auth_ep[512] = {0}, tok_ep[512] = {0}, reg_ep[512] = {0};
    if (!discover_endpoints(srv, ext, auth_ep, sizeof(auth_ep), tok_ep, sizeof(tok_ep), reg_ep, sizeof(reg_ep))) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to discover OAuth endpoints for '%s'", server_name);
        }
        return -1;
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to create loopback socket");
        }
        return -1;
    }
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(lfd, 2) != 0) {
        close(lfd);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to bind OAuth loopback listener");
        }
        return -1;
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(lfd, (struct sockaddr*)&addr, &alen) != 0) {
        close(lfd);
        return -1;
    }
    unsigned port = ntohs(addr.sin_port);

    coding_mcp_oauth_pending_t* p = (coding_mcp_oauth_pending_t*)calloc(1, sizeof(*p));
    if (!p) {
        close(lfd);
        return -1;
    }
    p->listen_fd = lfd;
    snprintf(p->server_name, sizeof(p->server_name), "%s", server_name);
    snprintf(p->redirect_uri, sizeof(p->redirect_uri), "http://127.0.0.1:%u/callback", port);
    snprintf(p->auth_endpoint, sizeof(p->auth_endpoint), "%s", auth_ep);
    snprintf(p->token_endpoint, sizeof(p->token_endpoint), "%s", tok_ep);
    snprintf(p->resource_url, sizeof(p->resource_url), "%s", srv->url);
    snprintf(p->client_id, sizeof(p->client_id), "%s", ext->oauth_client_id);
    snprintf(p->client_secret, sizeof(p->client_secret), "%s", ext->oauth_client_secret);
    snprintf(p->scopes,
             sizeof(p->scopes),
             "%s",
             (scopes_override && scopes_override[0]) ? scopes_override : ext->oauth_scopes);

    /* Optional RFC 7591 Dynamic Client Registration */
    if (!p->client_id[0] && reg_ep[0] &&
        (!client_registration || strcmp(client_registration, "cimd") != 0)) {
        csilk_json_t* dcr = csilk_json_object();
        csilk_json_add_string(dcr, "client_name", "pico-agent");
        csilk_json_t* ruris = csilk_json_array();
        csilk_json_array_append(ruris, csilk_json_string_new(p->redirect_uri));
        csilk_json_add_array(dcr, "redirect_uris", ruris);
        csilk_json_add_string(dcr, "token_endpoint_auth_method", "none");
        char* dbody = csilk_json_serialize(dcr, NULL);
        csilk_json_free(dcr);
        long  dcode = 0;
        char* dresp = coding_lmcp_oauth_priv_http_req(reg_ep, dbody, "application/json", &dcode);
        free(dbody);
        if (dresp && dcode >= 200 && dcode < 300) {
            csilk_json_t* dj = csilk_json_parse(dresp);
            const char*   dcid = dj ? csilk_json_get_string(dj, "client_id") : NULL;
            const char*   dcsec = dj ? csilk_json_get_string(dj, "client_secret") : NULL;
            if (dcid && dcid[0]) {
                snprintf(p->client_id, sizeof(p->client_id), "%s", dcid);
            }
            if (dcsec && dcsec[0]) {
                snprintf(p->client_secret, sizeof(p->client_secret), "%s", dcsec);
            }
            csilk_json_free(dj);
        }
        free(dresp);
    }
    if (!p->client_id[0]) {
        snprintf(p->client_id, sizeof(p->client_id), "pico-agent");
    }

    unsigned char rnd_v[32];
    unsigned char rnd_s[16];
    unsigned char rnd_l[12];
    if (RAND_bytes(rnd_v, sizeof(rnd_v)) != 1 || RAND_bytes(rnd_s, sizeof(rnd_s)) != 1 ||
        RAND_bytes(rnd_l, sizeof(rnd_l)) != 1) {
        coding_local_mcp_oauth_pending_free(p);
        return -1;
    }
    base64url_encode(rnd_v, sizeof(rnd_v), p->code_verifier, sizeof(p->code_verifier));
    base64url_encode(rnd_s, sizeof(rnd_s), p->state, sizeof(p->state));
    base64url_encode(rnd_l, sizeof(rnd_l), p->login_id, sizeof(p->login_id));

    unsigned char hash[32];
    unsigned int  hlen = 0;
    EVP_Digest(p->code_verifier, strlen(p->code_verifier), hash, &hlen, EVP_sha256(), NULL);
    char challenge[128];
    base64url_encode(hash, hlen, challenge, sizeof(challenge));

    char ecid[256], eredir[512], estate[128], escope[512];
    coding_lmcp_oauth_priv_url_encode(p->client_id, ecid, sizeof(ecid));
    coding_lmcp_oauth_priv_url_encode(p->redirect_uri, eredir, sizeof(eredir));
    coding_lmcp_oauth_priv_url_encode(p->state, estate, sizeof(estate));
    coding_lmcp_oauth_priv_url_encode(p->scopes, escope, sizeof(escope));

    if (out_auth_url && url_cap > 0) {
        int n = snprintf(out_auth_url,
                         url_cap,
                         "%s%sresponse_type=code&client_id=%s&redirect_uri=%s&state=%s&code_challenge=%s&code_challenge_method=S256%s%s",
                         p->auth_endpoint,
                         strchr(p->auth_endpoint, '?') ? "&" : "?",
                         ecid,
                         eredir,
                         estate,
                         challenge,
                         escope[0] ? "&scope=" : "",
                         escope[0] ? escope : "");
        if (n < 0 || (size_t)n >= url_cap) {
            coding_local_mcp_oauth_pending_free(p);
            return -1;
        }
    }
    if (out_login_id && login_cap > 0) {
        snprintf(out_login_id, login_cap, "%s", p->login_id);
    }
    if (out_pending) {
        *out_pending = p;
    } else {
        coding_local_mcp_oauth_pending_free(p);
    }
    return 0;
}
