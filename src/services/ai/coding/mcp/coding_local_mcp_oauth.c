#include "services/ai/coding/mcp/coding_local_mcp_priv.h"
#include "common/http_safety.h"
#include "services/ai/tools/mcp/mcp_client.h"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern bool mf_mcp_config_allow_local(void);

struct coding_mcp_oauth_pending_s {
    char server_name[128];
    char login_id[64];
    char redirect_uri[256];
    char token_endpoint[512];
    char auth_endpoint[512];
    char resource_url[512];
    char client_id[256];
    char client_secret[256];
    char code_verifier[128];
    char state[64];
    char scopes[256];
    int  listen_fd;
};

static bool
oauth_store_path(char* out, size_t cap)
{
    char home[PATH_MAX];
    if (!coding_lmcp_get_pico_home(home, sizeof(home))) {
        return false;
    }
    if (coding_lmcp_ensure_dir(home) != 0) {
        return false;
    }
    return snprintf(out, cap, "%s/mcp_oauth.json", home) < (int)cap;
}

static int
write_json_atomic_0600(const char* path, const csilk_json_t* doc)
{
    char tmp[PATH_MAX + 32];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t slen = 0;
    char*  data = csilk_json_serialize(doc, &slen);
    if (!data) {
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        OPENSSL_cleanse(data, slen);
        free(data);
        return -1;
    }
    (void)fchmod(fd, 0600);
    size_t off = 0;
    int    rc = 0;
    while (off < slen) {
        ssize_t w = write(fd, data + off, slen - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    OPENSSL_cleanse(data, slen);
    free(data);
    if (close(fd) != 0) {
        rc = -1;
    }
    if (rc != 0 || rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    (void)chmod(path, 0600);
    return 0;
}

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

static size_t
curl_mem_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    char** buf_info = (char**)userdata;
    size_t total = size * nmemb;
    if (total > 1024 * 1024) {
        return 0;
    }
    size_t cur = buf_info[0] ? strlen(buf_info[0]) : 0;
    if (cur + total > 2 * 1024 * 1024) {
        return 0;
    }
    char* nb = (char*)realloc(buf_info[0], cur + total + 1);
    if (!nb) {
        return 0;
    }
    memcpy(nb + cur, ptr, total);
    nb[cur + total] = '\0';
    buf_info[0] = nb;
    return total;
}

static char*
http_simple_req(const char* url, const char* post_body, const char* content_type, long* out_code)
{
    if (out_code) {
        *out_code = 0;
    }
    if (!url || !url[0]) {
        return NULL;
    }
    char url_buf[512];
    char resolve_entry[320] = {0};
    snprintf(url_buf, sizeof(url_buf), "%s", url);
    if (mf_http_validate_and_resolve_url(url_buf,
                                         sizeof(url_buf),
                                         mf_mcp_config_allow_local(),
                                         false,
                                         resolve_entry,
                                         sizeof(resolve_entry)) != 0) {
        return NULL;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        return NULL;
    }
    char*              resp = NULL;
    struct curl_slist* hdrs = NULL;
    if (content_type && content_type[0]) {
        char ct[128];
        snprintf(ct, sizeof(ct), "Content-Type: %s", content_type);
        hdrs = curl_slist_append(hdrs, ct);
    }
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    struct curl_slist* resolve_list = mf_http_curl_apply_security(curl, resolve_entry, NULL, false);
    curl_easy_setopt(curl, CURLOPT_URL, url_buf);
    if (post_body) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_mem_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
    CURLcode rc = curl_easy_perform(curl);
    long     code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (out_code) {
        *out_code = code;
    }
    if (resolve_list) {
        curl_slist_free_all(resolve_list);
    }
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        if (resp) {
            OPENSSL_cleanse(resp, strlen(resp));
            free(resp);
        }
        return NULL;
    }
    return resp;
}

static void
url_encode(const char* src, char* out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t            pos = 0;
    for (const unsigned char* p = (const unsigned char*)(src ? src : ""); *p && pos + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '%';
            out[pos++] = hex[(c >> 4) & 0xF];
            out[pos++] = hex[c & 0xF];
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

static int
save_token_entry(const char* server_name, const csilk_json_t* entry)
{
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return -1;
    }
    csilk_json_t* raw = coding_lmcp_read_json_file(path);
    csilk_json_t* doc = (raw && csilk_json_is_object(raw)) ? csilk_json_copy(raw) : csilk_json_object();
    csilk_json_free(raw);
    if (!doc) {
        doc = csilk_json_object();
    }
    csilk_json_t* entry_copy = csilk_json_copy((csilk_json_t*)entry);
    if (!entry_copy || !csilk_json_replace_object(doc, server_name, entry_copy)) {
        csilk_json_free(entry_copy);
        csilk_json_free(doc);
        return -1;
    }
    int rc = write_json_atomic_0600(path, doc);
    csilk_json_free(doc);
    return rc;
}

bool
coding_local_mcp_oauth_has_token(const char* server_name)
{
    if (!server_name || !server_name[0]) {
        return false;
    }
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return false;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return false;
    }
    const csilk_json_t* e = csilk_json_get_object(doc, server_name);
    const char*         at = e ? csilk_json_get_string(e, "access_token") : NULL;
    bool                has = (at && at[0] != '\0');
    csilk_json_free(doc);
    return has;
}

int
coding_local_mcp_oauth_logout(const char* server_name, char* err_buf, size_t err_cap)
{
    if (!server_name || !server_name[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "server name is required");
        }
        return -1;
    }
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return -1;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return 0;
    }
    csilk_json_t* next = csilk_json_object();
    size_t        n = csilk_json_object_size(doc);
    for (size_t i = 0; i < n; i++) {
        const char* k = csilk_json_object_key(doc, i);
        if (k && strcmp(k, server_name) != 0) {
            csilk_json_add_object(next, k, csilk_json_copy((csilk_json_t*)csilk_json_object_val(doc, i)));
        }
    }
    csilk_json_free(doc);
    int rc = write_json_atomic_0600(path, next);
    csilk_json_free(next);
    return rc;
}

int
coding_local_mcp_oauth_get_bearer(const char* server_name, char* out_tok, size_t tok_cap)
{
    if (!server_name || !server_name[0] || !out_tok || tok_cap == 0) {
        return -1;
    }
    out_tok[0] = '\0';
    char path[PATH_MAX];
    if (!oauth_store_path(path, sizeof(path))) {
        return -1;
    }
    csilk_json_t* doc = coding_lmcp_read_json_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return -1;
    }
    const csilk_json_t* e = csilk_json_get_object(doc, server_name);
    if (!e || !csilk_json_is_object(e)) {
        csilk_json_free(doc);
        return -1;
    }
    const char* at = csilk_json_get_string(e, "access_token");
    const char* rt = csilk_json_get_string(e, "refresh_token");
    const char* te = csilk_json_get_string(e, "token_endpoint");
    const char* cid = csilk_json_get_string(e, "client_id");
    const char* csec = csilk_json_get_string(e, "client_secret");
    int64_t     exp = csilk_json_as_int64(csilk_json_get(e, "expires_at"), 0);
    int64_t     now = (int64_t)time(NULL);

    if (at && at[0] && (exp == 0 || now + 60 < exp)) {
        snprintf(out_tok, tok_cap, "%s", at);
        csilk_json_free(doc);
        return 0;
    }
    if (rt && rt[0] && te && te[0]) {
        char ert[512], ecid[256], ecsec[256];
        url_encode(rt, ert, sizeof(ert));
        url_encode(cid ? cid : "", ecid, sizeof(ecid));
        url_encode(csec ? csec : "", ecsec, sizeof(ecsec));
        char body[1536];
        if (ecsec[0]) {
            snprintf(body,
                     sizeof(body),
                     "grant_type=refresh_token&refresh_token=%s&client_id=%s&client_secret=%s",
                     ert,
                     ecid,
                     ecsec);
        } else {
            snprintf(body,
                     sizeof(body),
                     "grant_type=refresh_token&refresh_token=%s&client_id=%s",
                     ert,
                     ecid);
        }
        long  code = 0;
        char* raw = http_simple_req(te, body, "application/x-www-form-urlencoded", &code);
        OPENSSL_cleanse(body, sizeof(body));
        if (raw && code >= 200 && code < 300) {
            csilk_json_t* tok_obj = csilk_json_parse(raw);
            OPENSSL_cleanse(raw, strlen(raw));
            free(raw);
            if (tok_obj && csilk_json_is_object(tok_obj)) {
                const char* nat = csilk_json_get_string(tok_obj, "access_token");
                if (nat && nat[0]) {
                    csilk_json_t* updated = csilk_json_copy((csilk_json_t*)e);
                    csilk_json_replace_object(updated, "access_token", csilk_json_string_new(nat));
                    const char* nrt = csilk_json_get_string(tok_obj, "refresh_token");
                    if (nrt && nrt[0]) {
                        csilk_json_replace_object(updated, "refresh_token", csilk_json_string_new(nrt));
                    }
                    int64_t ei = csilk_json_as_int64(csilk_json_get(tok_obj, "expires_in"), 3600);
                    csilk_json_replace_object(updated, "expires_at", csilk_json_number((double)(now + ei)));
                    (void)save_token_entry(server_name, updated);
                    csilk_json_free(updated);
                    snprintf(out_tok, tok_cap, "%s", nat);
                    csilk_json_free(tok_obj);
                    csilk_json_free(doc);
                    return 0;
                }
            }
            csilk_json_free(tok_obj);
        } else if (raw) {
            OPENSSL_cleanse(raw, strlen(raw));
            free(raw);
        }
    }
    if (at && at[0]) {
        snprintf(out_tok, tok_cap, "%s", at);
        csilk_json_free(doc);
        return 0;
    }
    csilk_json_free(doc);
    return -1;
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
    char* raw = http_simple_req(prm_url, NULL, NULL, &code);
    if (raw && code >= 200 && code < 300) {
        csilk_json_t* j = csilk_json_parse(raw);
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
    raw = http_simple_req(asm_url, NULL, NULL, &code);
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
        char* dresp = http_simple_req(reg_ep, dbody, "application/json", &dcode);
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
    url_encode(p->client_id, ecid, sizeof(ecid));
    url_encode(p->redirect_uri, eredir, sizeof(eredir));
    url_encode(p->state, estate, sizeof(estate));
    url_encode(p->scopes, escope, sizeof(escope));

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

static bool
extract_query_param(const char* query, const char* key, char* out, size_t cap)
{
    out[0] = '\0';
    size_t klen = strlen(key);
    const char* p = query;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char* v = p + klen + 1;
            const char* amp = strchr(v, '&');
            size_t len = amp ? (size_t)(amp - v) : strlen(v);
            if (len >= cap) {
                len = cap - 1;
            }
            memcpy(out, v, len);
            out[len] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) {
            p++;
        }
    }
    return false;
}

int
coding_local_mcp_oauth_await_login(coding_mcp_oauth_pending_t* pending,
                                   int                         timeout_sec,
                                   char*                       err_buf,
                                   size_t                      err_cap)
{
    if (!pending || pending->listen_fd < 0) {
        return -1;
    }
    if (timeout_sec <= 0) {
        timeout_sec = 120;
    }
    struct pollfd pfd = {.fd = pending->listen_fd, .events = POLLIN, .revents = 0};
    int prc = poll(&pfd, 1, timeout_sec * 1000);
    if (prc <= 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth callback timed out");
        }
        return -1;
    }
    int cfd = accept(pending->listen_fd, NULL, NULL);
    if (cfd < 0) {
        return -1;
    }
    char    req[4096];
    ssize_t n = read(cfd, req, sizeof(req) - 1);
    if (n <= 0) {
        close(cfd);
        return -1;
    }
    req[n] = '\0';
    char* sp1 = strchr(req, ' ');
    char* sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
    if (!sp1 || !sp2) {
        close(cfd);
        return -1;
    }
    *sp2 = '\0';
    char* qmark = strchr(sp1 + 1, '?');
    if (!qmark) {
        close(cfd);
        return -1;
    }
    char code[512] = {0}, state[128] = {0};
    extract_query_param(qmark + 1, "code", code, sizeof(code));
    extract_query_param(qmark + 1, "state", state, sizeof(state));

    bool ok_state = (state[0] && strcmp(state, pending->state) == 0 && code[0]);
    const char* http_reply = ok_state
        ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
          "<html><body><h3>Authorization complete. You may close this window.</h3></body></html>"
        : "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n"
          "Invalid OAuth callback state or missing code.";
    ssize_t hw = write(cfd, http_reply, strlen(http_reply));
    (void)hw;
    close(cfd);

    if (!ok_state) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth callback state mismatch or missing code");
        }
        return -1;
    }

    char ecid[256], ecsec[256], eredir[512], ecode[512], ever[256];
    url_encode(pending->client_id, ecid, sizeof(ecid));
    url_encode(pending->client_secret, ecsec, sizeof(ecsec));
    url_encode(pending->redirect_uri, eredir, sizeof(eredir));
    url_encode(code, ecode, sizeof(ecode));
    url_encode(pending->code_verifier, ever, sizeof(ever));

    char body[2048];
    if (ecsec[0]) {
        snprintf(body,
                 sizeof(body),
                 "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&client_secret=%s&code_verifier=%s",
                 ecode,
                 eredir,
                 ecid,
                 ecsec,
                 ever);
    } else {
        snprintf(body,
                 sizeof(body),
                 "grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s",
                 ecode,
                 eredir,
                 ecid,
                 ever);
    }
    long  tcode = 0;
    char* raw = http_simple_req(pending->token_endpoint, body, "application/x-www-form-urlencoded", &tcode);
    OPENSSL_cleanse(body, sizeof(body));
    if (!raw || tcode < 200 || tcode >= 300) {
        if (raw) {
            OPENSSL_cleanse(raw, strlen(raw));
            free(raw);
        }
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth token exchange failed (HTTP %ld)", tcode);
        }
        return -1;
    }
    csilk_json_t* tok_obj = csilk_json_parse(raw);
    OPENSSL_cleanse(raw, strlen(raw));
    free(raw);
    const char* at = tok_obj ? csilk_json_get_string(tok_obj, "access_token") : NULL;
    if (!at || !at[0]) {
        csilk_json_free(tok_obj);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "OAuth token response missing access_token");
        }
        return -1;
    }

    int64_t       now = (int64_t)time(NULL);
    int64_t       ei = csilk_json_as_int64(csilk_json_get(tok_obj, "expires_in"), 3600);
    const char*   rt = csilk_json_get_string(tok_obj, "refresh_token");
    const char*   tt = csilk_json_get_string(tok_obj, "token_type");
    const char*   sc = csilk_json_get_string(tok_obj, "scope");
    csilk_json_t* entry = csilk_json_object();
    csilk_json_add_string(entry, "access_token", at);
    if (rt && rt[0]) {
        csilk_json_add_string(entry, "refresh_token", rt);
    }
    csilk_json_add_string(entry, "token_type", (tt && tt[0]) ? tt : "Bearer");
    csilk_json_add_int(entry, "expires_at", now + ei);
    if (sc && sc[0]) {
        csilk_json_add_string(entry, "scope", sc);
    }
    csilk_json_add_string(entry, "client_id", pending->client_id);
    if (pending->client_secret[0]) {
        csilk_json_add_string(entry, "client_secret", pending->client_secret);
    }
    csilk_json_add_string(entry, "authorization_endpoint", pending->auth_endpoint);
    csilk_json_add_string(entry, "token_endpoint", pending->token_endpoint);
    csilk_json_add_string(entry, "resource_url", pending->resource_url);
    int rc = save_token_entry(pending->server_name, entry);
    csilk_json_free(entry);
    csilk_json_free(tok_obj);
    return rc;
}

void
coding_local_mcp_oauth_pending_free(coding_mcp_oauth_pending_t* pending)
{
    if (!pending) {
        return;
    }
    if (pending->listen_fd >= 0) {
        close(pending->listen_fd);
    }
    OPENSSL_cleanse(pending->client_secret, sizeof(pending->client_secret));
    OPENSSL_cleanse(pending->code_verifier, sizeof(pending->code_verifier));
    free(pending);
}
