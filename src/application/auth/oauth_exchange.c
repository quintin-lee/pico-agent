#include "application/auth/auth_internal.h"

typedef struct {
    char*  data;
    size_t size;
    size_t cap;
} oauth_curl_buf_t;

static size_t
oauth_curl_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    static const size_t MAX_OAUTH_RESP = 1024U * 1024U;
    oauth_curl_buf_t*   b = (oauth_curl_buf_t*)userdata;
    if (!b || !ptr || !b->data) {
        return 0;
    }
    if (size != 0 && nmemb > SIZE_MAX / size) {
        return 0;
    }
    size_t total = size * nmemb;
    if (total > MAX_OAUTH_RESP || b->size > MAX_OAUTH_RESP - total) {
        return 0;
    }
    if (b->size + total + 1 > b->cap) {
        size_t new_cap = (b->cap + total + 1) * 2;
        if (new_cap > MAX_OAUTH_RESP + 1) {
            new_cap = MAX_OAUTH_RESP + 1;
        }
        char* nd = realloc(b->data, new_cap);
        if (!nd) {
            return 0;
        }
        b->data = nd;
        b->cap = new_cap;
    }
    memcpy(b->data + b->size, ptr, total);
    b->size += total;
    b->data[b->size] = '\0';
    return total;
}

int
mf_auth_oauth_exchange_github(const char* code,
                              const char* code_verifier,
                              char*       out_oauth_id,
                              size_t      id_cap,
                              char*       out_username,
                              size_t      un_cap)
{
    const char* client_id = config_secret_get("OAUTH_GITHUB_CLIENT_ID", NULL, 0);
    const char* client_secret = config_secret_get("OAUTH_GITHUB_CLIENT_SECRET", NULL, 0);
    if (!client_id || !client_id[0] || !client_secret || !client_secret[0]) {
        return -2; /* Not configured */
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        return -1;
    }

    char* enc_code = curl_easy_escape(curl, code, (int)strlen(code));
    char* enc_ver = (code_verifier && code_verifier[0])
                        ? curl_easy_escape(curl, code_verifier, (int)strlen(code_verifier))
                        : NULL;
    if (!enc_code) {
        if (enc_ver) {
            OPENSSL_cleanse(enc_ver, strlen(enc_ver));
            curl_free(enc_ver);
        }
        curl_easy_cleanup(curl);
        return -1;
    }

    char post_fields[1536];
    int  pf_n = enc_ver ? snprintf(post_fields,
                                   sizeof(post_fields),
                                   "client_id=%s&client_secret=%s&code=%s&code_verifier=%s",
                                   client_id,
                                   client_secret,
                                   enc_code,
                                   enc_ver)
                        : snprintf(post_fields,
                                   sizeof(post_fields),
                                   "client_id=%s&client_secret=%s&code=%s",
                                   client_id,
                                   client_secret,
                                   enc_code);
    curl_free(enc_code);
    if (enc_ver) {
        OPENSSL_cleanse(enc_ver, strlen(enc_ver));
        curl_free(enc_ver);
    }
    if (pf_n < 0 || (size_t)pf_n >= sizeof(post_fields)) {
        OPENSSL_cleanse(post_fields, sizeof(post_fields));
        curl_easy_cleanup(curl);
        return -1;
    }

    struct curl_slist* headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "User-Agent: pico-agent");

    oauth_curl_buf_t buf = {.data = malloc(4096), .size = 0, .cap = 4096};
    if (!buf.data) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return -1;
    }
    buf.data[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_URL, "https://github.com/login/oauth/access_token");
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_fields);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, oauth_curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode res = curl_easy_perform(curl);
    OPENSSL_cleanse(post_fields, sizeof(post_fields));
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (res != CURLE_OK || http_code != 200 || !buf.data || buf.size == 0) {
        if (buf.data) {
            free(buf.data);
        }
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return -1;
    }

    csilk_json_t* tok_resp = csilk_json_parse(buf.data);
    free(buf.data);
    if (!tok_resp) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return -1;
    }
    const char* access_tok = csilk_json_get_string(tok_resp, "access_token");
    if (!access_tok || !access_tok[0]) {
        csilk_json_free(tok_resp);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return -1;
    }

    char auth_hdr[512];
    snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", access_tok);
    curl_slist_free_all(headers);
    headers = NULL;
    headers = curl_slist_append(headers, auth_hdr);
    OPENSSL_cleanse(auth_hdr, sizeof(auth_hdr));
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "User-Agent: pico-agent");
    csilk_json_free(tok_resp);

    oauth_curl_buf_t user_buf = {.data = malloc(8192), .size = 0, .cap = 8192};
    if (!user_buf.data) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return -1;
    }
    user_buf.data[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_URL, "https://api.github.com/user");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &user_buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || http_code != 200 || !user_buf.data || user_buf.size == 0) {
        if (user_buf.data) {
            free(user_buf.data);
        }
        return -1;
    }

    csilk_json_t* u_resp = csilk_json_parse(user_buf.data);
    free(user_buf.data);
    if (!u_resp) {
        return -1;
    }

    int64_t     gh_id = csilk_json_as_int64(csilk_json_get(u_resp, "id"), 0);
    const char* gh_login = csilk_json_get_string(u_resp, "login");
    if (gh_id <= 0) {
        csilk_json_free(u_resp);
        return -1;
    }
    snprintf(out_oauth_id, id_cap, "%lld", (long long)gh_id);
    snprintf(out_username, un_cap, "%s", gh_login ? gh_login : out_oauth_id);
    csilk_json_free(u_resp);
    return 0;
}

int
mf_auth_oauth_exchange_oidc(const char* code,
                            const char* code_verifier,
                            const char* expected_nonce,
                            char*       out_oauth_id,
                            size_t      id_cap,
                            char*       out_username,
                            size_t      un_cap)
{
    char client_id[256] = {0};
    char client_secret[512] = {0};
    char token_url[512] = {0};
    char userinfo_url[512] = {0};
    char jwks_url[512] = {0};
    char issuer[512] = {0};
    char redirect_uri[512] = {0};
    char allow_local_buf[16] = {0};

    if (!config_secret_get("OAUTH_OIDC_CLIENT_ID", client_id, sizeof(client_id)) || !client_id[0] ||
        !config_secret_get("OAUTH_OIDC_CLIENT_SECRET", client_secret, sizeof(client_secret)) ||
        !client_secret[0] ||
        !config_env_get("OAUTH_OIDC_TOKEN_URL", token_url, sizeof(token_url), NULL) ||
        !token_url[0]) {
        OPENSSL_cleanse(client_id, sizeof(client_id));
        OPENSSL_cleanse(client_secret, sizeof(client_secret));
        return -2;
    }
    config_env_get("OAUTH_OIDC_USERINFO_URL", userinfo_url, sizeof(userinfo_url), NULL);
    config_env_get("OAUTH_OIDC_JWKS_URL", jwks_url, sizeof(jwks_url), NULL);
    config_env_get("OAUTH_OIDC_ISSUER", issuer, sizeof(issuer), NULL);
    config_env_get("OAUTH_OIDC_REDIRECT_URI", redirect_uri, sizeof(redirect_uri), NULL);
    config_env_get("OAUTH_OIDC_ALLOW_LOCAL", allow_local_buf, sizeof(allow_local_buf), "0");
    bool allow_local =
        (strcmp(allow_local_buf, "1") == 0 || strcasecmp(allow_local_buf, "true") == 0);

    CURL* esc = curl_easy_init();
    if (!esc) {
        OPENSSL_cleanse(client_id, sizeof(client_id));
        OPENSSL_cleanse(client_secret, sizeof(client_secret));
        return -1;
    }
    char* enc_code = curl_easy_escape(esc, code, (int)strlen(code));
    char* enc_cid = curl_easy_escape(esc, client_id, (int)strlen(client_id));
    char* enc_csec = curl_easy_escape(esc, client_secret, (int)strlen(client_secret));
    char* enc_redir =
        redirect_uri[0] ? curl_easy_escape(esc, redirect_uri, (int)strlen(redirect_uri)) : NULL;
    char* enc_ver = (code_verifier && code_verifier[0])
                        ? curl_easy_escape(esc, code_verifier, (int)strlen(code_verifier))
                        : NULL;

    char post_fields[3072];
    int  pf_n = -1;
    if (enc_code && enc_cid && enc_csec) {
        pf_n = snprintf(post_fields,
                        sizeof(post_fields),
                        "grant_type=authorization_code&code=%s&client_id=%s&client_secret=%s",
                        enc_code,
                        enc_cid,
                        enc_csec);
        if (pf_n > 0 && (size_t)pf_n < sizeof(post_fields) && enc_redir) {
            int rem = (int)sizeof(post_fields) - pf_n;
            int add = snprintf(post_fields + pf_n, (size_t)rem, "&redirect_uri=%s", enc_redir);
            pf_n = (add > 0 && add < rem) ? (pf_n + add) : -1;
        }
        if (pf_n > 0 && (size_t)pf_n < sizeof(post_fields) && enc_ver) {
            int rem = (int)sizeof(post_fields) - pf_n;
            int add = snprintf(post_fields + pf_n, (size_t)rem, "&code_verifier=%s", enc_ver);
            pf_n = (add > 0 && add < rem) ? (pf_n + add) : -1;
        }
    }
    if (enc_code) {
        curl_free(enc_code);
    }
    if (enc_cid) {
        curl_free(enc_cid);
    }
    if (enc_csec) {
        OPENSSL_cleanse(enc_csec, strlen(enc_csec));
        curl_free(enc_csec);
    }
    if (enc_redir) {
        curl_free(enc_redir);
    }
    if (enc_ver) {
        OPENSSL_cleanse(enc_ver, strlen(enc_ver));
        curl_free(enc_ver);
    }
    curl_easy_cleanup(esc);
    OPENSSL_cleanse(client_secret, sizeof(client_secret));

    if (pf_n < 0 || (size_t)pf_n >= sizeof(post_fields)) {
        OPENSSL_cleanse(post_fields, sizeof(post_fields));
        OPENSSL_cleanse(client_id, sizeof(client_id));
        return -1;
    }

    struct curl_slist* tok_hdrs = NULL;
    tok_hdrs = curl_slist_append(tok_hdrs, "Accept: application/json");
    tok_hdrs = curl_slist_append(tok_hdrs, "Content-Type: application/x-www-form-urlencoded");
    tok_hdrs = curl_slist_append(tok_hdrs, "User-Agent: pico-agent");

    char* tok_body = NULL;
    int   http_rc =
        mf_auth_oidc_http_request(token_url, post_fields, tok_hdrs, allow_local, &tok_body);
    OPENSSL_cleanse(post_fields, sizeof(post_fields));
    curl_slist_free_all(tok_hdrs);
    if (http_rc != 0 || !tok_body) {
        OPENSSL_cleanse(client_id, sizeof(client_id));
        return -1;
    }

    csilk_json_t* tok_resp = csilk_json_parse(tok_body);
    OPENSSL_cleanse(tok_body, strlen(tok_body));
    free(tok_body);
    if (!tok_resp) {
        OPENSSL_cleanse(client_id, sizeof(client_id));
        return -1;
    }

    const char* access_tok = csilk_json_get_string(tok_resp, "access_token");
    const char* id_token = csilk_json_get_string(tok_resp, "id_token");

    bool has_id_sub = false;
    char id_sub[128] = {0};
    char id_user[128] = {0};

    if (!jwks_url[0] && !userinfo_url[0]) {
        /* Reject unauthenticated OIDC identity claims when neither JWKS nor UserInfo is configured */
        csilk_json_free(tok_resp);
        OPENSSL_cleanse(client_id, sizeof(client_id));
        return -1;
    }

    if (id_token && id_token[0] && jwks_url[0]) {
        char* jwks_body = NULL;
        if (mf_auth_oidc_http_request(jwks_url, NULL, NULL, allow_local, &jwks_body) != 0 ||
            !jwks_body) {
            csilk_json_free(tok_resp);
            OPENSSL_cleanse(client_id, sizeof(client_id));
            return -1;
        }
        int vrc = auth_oidc_verify_id_token_ex(id_token,
                                               client_id,
                                               issuer[0] ? issuer : NULL,
                                               (expected_nonce && expected_nonce[0]) ? expected_nonce
                                                                                     : NULL,
                                               jwks_body,
                                               0,
                                               id_sub,
                                               sizeof(id_sub),
                                               id_user,
                                               sizeof(id_user));
        free(jwks_body);
        if (vrc != 0) {
            csilk_json_free(tok_resp);
            OPENSSL_cleanse(client_id, sizeof(client_id));
            return (expected_nonce && expected_nonce[0]) ? -3 : -1;
        }
        has_id_sub = true;
    } else if (id_token && id_token[0] && expected_nonce && expected_nonce[0]) {
        char tmp_sub[128] = {0};
        if (auth_oidc_verify_id_token_ex(id_token,
                                         client_id,
                                         issuer[0] ? issuer : NULL,
                                         expected_nonce,
                                         NULL,
                                         0,
                                         tmp_sub,
                                         sizeof(tmp_sub),
                                         NULL,
                                         0) != 0) {
            csilk_json_free(tok_resp);
            OPENSSL_cleanse(client_id, sizeof(client_id));
            return -3;
        }
    } else if (jwks_url[0] && expected_nonce && expected_nonce[0] && !userinfo_url[0]) {
        csilk_json_free(tok_resp);
        OPENSSL_cleanse(client_id, sizeof(client_id));
        return -3;
    }
    OPENSSL_cleanse(client_id, sizeof(client_id));

    bool has_ui_sub = false;
    char ui_sub[128] = {0};
    char ui_user[128] = {0};

    if (userinfo_url[0] && access_tok && access_tok[0]) {
        char auth_hdr[1024];
        int  ahn = snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", access_tok);
        if (ahn < 0 || (size_t)ahn >= sizeof(auth_hdr)) {
            OPENSSL_cleanse(auth_hdr, sizeof(auth_hdr));
            csilk_json_free(tok_resp);
            return -1;
        }
        struct curl_slist* ui_hdrs = NULL;
        ui_hdrs = curl_slist_append(ui_hdrs, auth_hdr);
        OPENSSL_cleanse(auth_hdr, sizeof(auth_hdr));
        ui_hdrs = curl_slist_append(ui_hdrs, "Accept: application/json");
        ui_hdrs = curl_slist_append(ui_hdrs, "User-Agent: pico-agent");

        char* ui_body = NULL;
        int   ui_rc = mf_auth_oidc_http_request(userinfo_url, NULL, ui_hdrs, allow_local, &ui_body);
        curl_slist_free_all(ui_hdrs);
        if (ui_rc == 0 && ui_body) {
            csilk_json_t* ui_resp = csilk_json_parse(ui_body);
            free(ui_body);
            if (ui_resp) {
                const char* sub = csilk_json_get_string(ui_resp, "sub");
                const char* pref = csilk_json_get_string(ui_resp, "preferred_username");
                const char* email = csilk_json_get_string(ui_resp, "email");
                const char* name = csilk_json_get_string(ui_resp, "name");
                if (sub && sub[0]) {
                    snprintf(ui_sub, sizeof(ui_sub), "%s", sub);
                    const char* pick =
                        (pref && pref[0])
                            ? pref
                            : ((email && email[0]) ? email : ((name && name[0]) ? name : sub));
                    snprintf(ui_user, sizeof(ui_user), "%s", pick);
                    has_ui_sub = true;
                }
                csilk_json_free(ui_resp);
            }
        } else {
            free(ui_body);
        }
    }
    csilk_json_free(tok_resp);

    if (has_id_sub && has_ui_sub && strcmp(id_sub, ui_sub) != 0) {
        /* Prevent sub-substitution mismatch between ID Token and UserInfo */
        return -1;
    }

    if (has_ui_sub) {
        snprintf(out_oauth_id, id_cap, "%s", ui_sub);
        snprintf(out_username, un_cap, "%s", ui_user[0] ? ui_user : ui_sub);
        return 0;
    }
    if (has_id_sub) {
        snprintf(out_oauth_id, id_cap, "%s", id_sub);
        snprintf(out_username, un_cap, "%s", id_user[0] ? id_user : id_sub);
        return 0;
    }
    return -1;
}
