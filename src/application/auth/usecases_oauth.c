#include "application/auth/auth_internal.h"
#include "infrastructure/config/secret.h"
#include <stdatomic.h>

#define MF_OAUTH_STATE_TTL_SEC 600

/* The OAuth mock switch is frozen once at startup from the PICO_AGENT_TEST_OAUTH_MOCK environment variable.
   Do not call getenv repeatedly on the request path (the old implementation called getenv on every callback,
   so accidentally setting the variable in production could forge arbitrary OAuth users). The environment variable is
   set by the test harness/CI at process start and is not re-read at runtime; tests can re-freeze it in-process to
   simulate different startup environments.
   The mock is only honored when the process is in test mode (config_secret_is_test_mode(): PICO_AGENT_TEST /
   CI environment or an explicit test override). A stray PICO_AGENT_TEST_OAUTH_MOCK=1 in a production
   environment therefore cannot forge OAuth users even if it leaks into the process env. */
static _Atomic int s_oauth_mock_enabled = -1; /* -1 unresolved */
static int
oauth_mock_enabled(void)
{
    int enabled = atomic_load_explicit(&s_oauth_mock_enabled, memory_order_acquire);
    if (enabled < 0) {
        const char* e = getenv("PICO_AGENT_TEST_OAUTH_MOCK");
        enabled = (e && strcmp(e, "1") == 0 && config_secret_is_test_mode()) ? 1 : 0;
        atomic_store_explicit(&s_oauth_mock_enabled, enabled, memory_order_release);
    }
    return enabled;
}

void
auth_oauth_mock_reset(void)
{
    atomic_store_explicit(&s_oauth_mock_enabled, -1, memory_order_release);
}

static int
oauth_issue_pkce_state(csilk_db_pool_t*       pool,
                       const char* provider,
                       bool        with_nonce,
                       int64_t     now_ts,
                       char*       out_state,
                       size_t      state_cap,
                       char*       out_challenge,
                       size_t      chal_cap,
                       char*       out_nonce,
                       size_t      nonce_cap)
{
    char verifier[64] = {0};
    if (mf_oauth_generate_random_token(out_state, state_cap) != 0 ||
        mf_oauth_generate_random_token(verifier, sizeof(verifier)) != 0 ||
        mf_oauth_pkce_s256_challenge(verifier, out_challenge, chal_cap) != 0 ||
        (with_nonce && mf_oauth_generate_random_token(out_nonce, nonce_cap) != 0) ||
        mf_auth_repo_oauth_state_create(pool,
                                        out_state,
                                        provider,
                                        verifier,
                                        with_nonce ? out_nonce : "",
                                        now_ts + MF_OAUTH_STATE_TTL_SEC,
                                        now_ts) != 0) {
        OPENSSL_cleanse(verifier, sizeof(verifier));
        return -1;
    }
    OPENSSL_cleanse(verifier, sizeof(verifier));
    return 0;
}

int
auth_usecase_oauth_providers(csilk_db_pool_t*                  pool,
                             csilk_json_t**         out_data,
                             auth_usecase_result_t* out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !out_data) {
        out_res->code = (!pool) ? 500 : 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Invalid parameter");
        return -1;
    }

    int64_t       now_ts = (int64_t)time(NULL);
    csilk_json_t* providers = csilk_json_array();
    const char*   gh_client_id = config_secret_get("OAUTH_GITHUB_CLIENT_ID", NULL, 0);
    if (gh_client_id && gh_client_id[0]) {
        char state[64] = {0};
        char challenge[64] = {0};
        if (oauth_issue_pkce_state(pool,
                                   "github",
                                   false,
                                   now_ts,
                                   state,
                                   sizeof(state),
                                   challenge,
                                   sizeof(challenge),
                                   NULL,
                                   0) != 0) {
            csilk_json_free(providers);
            out_res->code = 500;
            snprintf(out_res->message, sizeof(out_res->message), "Failed to generate GitHub OAuth state");
            return -1;
        }

        csilk_json_t* gh = csilk_json_object();
        csilk_json_add_string(gh, "id", "github");
        csilk_json_add_string(gh, "name", "GitHub");
        csilk_json_add_string(gh, "icon", "ph:github-logo");
        char auth_url[1024];
        snprintf(auth_url,
                 sizeof(auth_url),
                 "https://github.com/login/oauth/authorize?client_id=%s&scope=read:user,user:email"
                 "&state=%s&code_challenge=%s&code_challenge_method=S256",
                 gh_client_id,
                 state,
                 challenge);
        csilk_json_add_string(gh, "auth_url", auth_url);
        csilk_json_array_append(providers, gh);
    }

    char        oidc_client_id[256] = {0};
    char        oidc_auth_url[512] = {0};
    char        oidc_token_url[512] = {0};
    char        oidc_redirect_uri[512] = {0};
    const char* has_id =
        config_secret_get("OAUTH_OIDC_CLIENT_ID", oidc_client_id, sizeof(oidc_client_id));
    const char* has_auth =
        config_env_get("OAUTH_OIDC_AUTH_URL", oidc_auth_url, sizeof(oidc_auth_url), NULL);
    const char* has_tok =
        config_env_get("OAUTH_OIDC_TOKEN_URL", oidc_token_url, sizeof(oidc_token_url), NULL);
    const char* has_redir = config_env_get(
        "OAUTH_OIDC_REDIRECT_URI", oidc_redirect_uri, sizeof(oidc_redirect_uri), NULL);
    if (has_id && oidc_client_id[0] && has_auth && oidc_auth_url[0] && has_tok &&
        oidc_token_url[0]) {
        char state[64] = {0};
        char challenge[64] = {0};
        char nonce[64] = {0};
        if (oauth_issue_pkce_state(pool,
                                   "oidc",
                                   true,
                                   now_ts,
                                   state,
                                   sizeof(state),
                                   challenge,
                                   sizeof(challenge),
                                   nonce,
                                   sizeof(nonce)) != 0) {
            OPENSSL_cleanse(oidc_client_id, sizeof(oidc_client_id));
            csilk_json_free(providers);
            out_res->code = 500;
            snprintf(out_res->message, sizeof(out_res->message), "Failed to generate OIDC OAuth state");
            return -1;
        }

        csilk_json_t* oidc = csilk_json_object();
        csilk_json_add_string(oidc, "id", "oidc");
        csilk_json_add_string(oidc, "name", "Single Sign-On (OIDC)");
        csilk_json_add_string(oidc, "icon", "ph:key");
        char full_auth_url[2048];
        if (has_redir && oidc_redirect_uri[0]) {
            CURL* esc_curl = curl_easy_init();
            char* enc_redir =
                esc_curl
                    ? curl_easy_escape(esc_curl, oidc_redirect_uri, (int)strlen(oidc_redirect_uri))
                    : NULL;
            snprintf(full_auth_url,
                     sizeof(full_auth_url),
                     "%s?client_id=%s&redirect_uri=%s&response_type=code&scope=openid%%20profile%%"
                     "20email&state=%s&code_challenge=%s&code_challenge_method=S256&nonce=%s",
                     oidc_auth_url,
                     oidc_client_id,
                     enc_redir ? enc_redir : oidc_redirect_uri,
                     state,
                     challenge,
                     nonce);
            if (enc_redir) {
                curl_free(enc_redir);
            }
            if (esc_curl) {
                curl_easy_cleanup(esc_curl);
            }
        } else {
            snprintf(full_auth_url,
                     sizeof(full_auth_url),
                     "%s?client_id=%s&response_type=code&scope=openid%%20profile%%20email"
                     "&state=%s&code_challenge=%s&code_challenge_method=S256&nonce=%s",
                     oidc_auth_url,
                     oidc_client_id,
                     state,
                     challenge,
                     nonce);
        }
        csilk_json_add_string(oidc, "auth_url", full_auth_url);
        csilk_json_array_append(providers, oidc);
    }
    OPENSSL_cleanse(oidc_client_id, sizeof(oidc_client_id));

    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_array(resp, "providers", providers);

    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}

int
auth_usecase_oauth_callback(csilk_db_pool_t*                       pool,
                            const oauth_callback_cmd_t* cmd,
                            csilk_json_t**              out_data,
                            auth_usecase_result_t*      out_res)
{
    if (!out_res) {
        return -1;
    }
    memset(out_res, 0, sizeof(*out_res));
    if (!pool || !cmd || !cmd->provider || !cmd->provider[0]) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "OAuth provider must not be empty");
        return -1;
    }

    if (!cmd->code || !cmd->code[0]) {
        out_res->code = 1002;
        snprintf(out_res->message, sizeof(out_res->message), "Authorization code must not be empty");
        return -1;
    }

    char provider_buf[64] = {0};
    strncpy(provider_buf, cmd->provider, sizeof(provider_buf) - 1);

    if (!cmd->state || !cmd->state[0]) {
        out_res->code = 1001;
        snprintf(out_res->message, sizeof(out_res->message), "Missing OAuth state");
        return -1;
    }

    mf_oauth_state_t oauth_state = {0};
    int              st_rc = mf_auth_repo_oauth_state_consume(
        pool, cmd->state, provider_buf, (int64_t)time(NULL), &oauth_state);
    if (st_rc != 0) {
        OPENSSL_cleanse(&oauth_state, sizeof(oauth_state));
        out_res->code = 1001;
        snprintf(out_res->message,
                 sizeof(out_res->message),
                 st_rc == -2 ? "OAuth state expired" : "OAuth state invalid or already used");
        return -1;
    }

    char oauth_id_buf[128] = {0};
    char username_buf[128] = {0};

    /* OAuth mock switch frozen at startup; see oauth_mock_enabled() */
    if (oauth_mock_enabled()) {
        if (strncmp(cmd->code, "mock_code_", 10) == 0) {
            snprintf(oauth_id_buf, sizeof(oauth_id_buf), "sub_%s", cmd->code + 10);
            snprintf(username_buf,
                     sizeof(username_buf),
                     "%s",
                     cmd->username && cmd->username[0] ? cmd->username : oauth_id_buf);
        } else {
            OPENSSL_cleanse(&oauth_state, sizeof(oauth_state));
            out_res->code = 1002;
            snprintf(
                out_res->message, sizeof(out_res->message), "OAuth authorization exchange failed (mock rejected code)");
            return -1;
        }
    } else {
        if (strcmp(provider_buf, "github") == 0) {
            int ex_rc = mf_auth_oauth_exchange_github(cmd->code,
                                                      oauth_state.code_verifier,
                                                      oauth_id_buf,
                                                      sizeof(oauth_id_buf),
                                                      username_buf,
                                                      sizeof(username_buf));
            if (ex_rc != 0) {
                OPENSSL_cleanse(&oauth_state, sizeof(oauth_state));
                out_res->code = 1002;
                snprintf(out_res->message,
                         sizeof(out_res->message),
                         ex_rc == -2 ? "GitHub OAuth server configuration is not ready" : "OAuth authorization exchange failed");
                return -1;
            }
        } else if (strcmp(provider_buf, "oidc") == 0) {
            int ex_rc = mf_auth_oauth_exchange_oidc(cmd->code,
                                                    oauth_state.code_verifier,
                                                    oauth_state.nonce,
                                                    oauth_id_buf,
                                                    sizeof(oauth_id_buf),
                                                    username_buf,
                                                    sizeof(username_buf));
            if (ex_rc != 0) {
                OPENSSL_cleanse(&oauth_state, sizeof(oauth_state));
                out_res->code = (ex_rc == -3) ? 1001 : 1002;
                snprintf(out_res->message,
                         sizeof(out_res->message),
                         ex_rc == -2 ? "OIDC OAuth server configuration is not ready"
                                     : (ex_rc == -3 ? "OIDC nonce or ID Token validation failed"
                                                    : "OAuth authorization exchange failed"));
                return -1;
            }
        } else {
            OPENSSL_cleanse(&oauth_state, sizeof(oauth_state));
            out_res->code = 1002;
            snprintf(out_res->message, sizeof(out_res->message), "Unsupported OAuth provider");
            return -1;
        }
    }
    OPENSSL_cleanse(&oauth_state, sizeof(oauth_state));

    mf_user_t oauth_user = {0};
    int       rc = mf_auth_repo_find_by_oauth(pool, provider_buf, oauth_id_buf, &oauth_user);

    int64_t user_id = -1;
    int     token_version = 0;
    char    final_username[128] = {0};

    if (rc == 0) {
        if (oauth_user.disabled) {
            out_res->code = 1004;
            snprintf(out_res->message, sizeof(out_res->message), "Account is disabled; please contact the administrator");
            return -1;
        }
        int is_2fa_active =
            oauth_user.totp_enabled || ((oauth_user.totp_secret[0] != '\0') &&
                                        (oauth_user.totp_backup_codes[0] != '\0' &&
                                         strcmp(oauth_user.totp_backup_codes, "[]") != 0));
        if (is_2fa_active) {
            char* temp_token =
                jwt_generate_temp_token(NULL, oauth_user.id, (int)oauth_user.token_version, 300);
            csilk_json_t* resp = csilk_json_object();
            csilk_json_add_bool(resp, "require_2fa", true);
            csilk_json_add_string(resp, "temp_token", temp_token ? temp_token : "");
            if (temp_token) {
                free(temp_token);
            }
            *out_data = resp;
            out_res->code = 0;
            snprintf(out_res->message, sizeof(out_res->message), "ok");
            return 0;
        }
        user_id = oauth_user.id;
        token_version = (int)oauth_user.token_version;
        snprintf(final_username, sizeof(final_username), "%s", oauth_user.username);
    } else {
        if (!mf_auth_is_registration_allowed()) {
            out_res->code = 1004;
            snprintf(out_res->message, sizeof(out_res->message), "User registration is currently disabled");
            return -1;
        }
        mf_user_t check_un = {0};
        if (mf_auth_repo_find_by_username(pool, username_buf, &check_un) == 0) {
            snprintf(final_username,
                     sizeof(final_username),
                     "%.115s_%d",
                     username_buf,
                     (int)(time(NULL) % 10000));
        } else {
            snprintf(final_username, sizeof(final_username), "%s", username_buf);
        }

        if (mf_auth_repo_create_oauth(pool, final_username, provider_buf, oauth_id_buf, &user_id) !=
                0 ||
            user_id <= 0) {
            out_res->code = 1002;
            snprintf(out_res->message, sizeof(out_res->message), "Failed to create linked OAuth user");
            return -1;
        }

        mf_auth_seed_new_user_defaults(pool, user_id);
    }

    char*         token = jwt_generate_token(NULL, user_id, token_version);
    csilk_json_t* resp = csilk_json_object();
    csilk_json_add_string(resp, "token", token ? token : "");
    csilk_json_add_number(resp, "expires_in", 86400);

    csilk_json_t* u_obj = csilk_json_object();
    csilk_json_add_number(u_obj, "id", (double)user_id);
    csilk_json_add_string(u_obj, "username", final_username);
    csilk_json_add_string(u_obj, "oauth_provider", provider_buf);
    csilk_json_add_object(resp, "user", u_obj);

    if (token) {
        free(token);
    }
    *out_data = resp;
    out_res->code = 0;
    snprintf(out_res->message, sizeof(out_res->message), "ok");
    return 0;
}
