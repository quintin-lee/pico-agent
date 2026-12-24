#include "interfaces/http/controllers/auth_controller.h"
#include "application/auth/usecases.h"
#include "infrastructure/config/key_manager.h"
#include "interfaces/http/middlewares/jwt_middleware.h"
#include "common/response.h"
#include "common/ctx.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
api_auth_register(csilk_ctx_t* c)
{
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    register_user_cmd_t cmd = {
        .username = csilk_json_get_string(body, "username"),
        .password_enc = csilk_json_get_string(body, "password_enc"),
        .plain_password = csilk_json_get_string(body, "password"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_register(db_get_pool(), &cmd, c, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else if (out_data) {
        respond_error_data(c, res.code ? res.code : 1002, res.message, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1002, res.message);
    }
}

void
api_auth_login(csilk_ctx_t* c)
{
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    login_user_cmd_t cmd = {
        .username = csilk_json_get_string(body, "username"),
        .password_enc = csilk_json_get_string(body, "password_enc"),
        .plain_password = csilk_json_get_string(body, "password"),
        .device_id = csilk_json_get_string(body, "device_id"),
        .device_name = csilk_json_get_string(body, "device_name"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_login(db_get_pool(), &cmd, c, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1001, res.message);
    }
}

void
api_auth_public_key(csilk_ctx_t* c)
{
    auth_public_key(c);
}

void
api_auth_me(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_me(db_get_pool(), user_id, &out_data, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else if (res.code == 1003) {
        respond_not_found(c);
    } else {
        respond_error(c, res.code ? res.code : 1001, res.message);
    }
}

void
api_auth_logout(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_logout(db_get_pool(), user_id, &res);

    if (rc == 0 && res.code == 0) {
        jwt_middleware_invalidate_user(user_id);
        respond_ok_null(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_auth_change_password(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    change_password_cmd_t cmd = {
        .user_id = user_id,
        .old_password_enc = csilk_json_get_string(body, "old_password_enc"),
        .new_password_enc = csilk_json_get_string(body, "new_password_enc"),
    };

    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_change_password(db_get_pool(), &cmd, c, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        jwt_middleware_invalidate_user(user_id);
        csilk_json_t* resp = csilk_json_object();
        csilk_json_add_number(resp, "code", 0);
        csilk_json_add_string(resp, "message", "Password changed successfully");
        respond_ok(c, resp);
    } else {
        respond_error(c, res.code ? res.code : 1002, res.message);
    }
}

void
api_auth_2fa_status(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_2fa_status(db_get_pool(), user_id, &out_data, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1001, res.message);
    }
}

void
api_auth_2fa_setup(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_2fa_setup(db_get_pool(), user_id, &out_data, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_auth_2fa_enable(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    enable_2fa_cmd_t cmd = {
        .user_id = user_id,
        .code = csilk_json_get_string(body, "code"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_2fa_enable(db_get_pool(), &cmd, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else if (out_data) {
        respond_error_data(c, res.code ? res.code : 1002, res.message, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1002, res.message);
    }
}

void
api_auth_2fa_disable(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t*     body = mf_bind_json(c);
    disable_2fa_cmd_t cmd = {
        .user_id = user_id,
        .password = body ? csilk_json_get_string(body, "password") : NULL,
        .password_enc = body ? csilk_json_get_string(body, "password_enc") : NULL,
        .code = body ? csilk_json_get_string(body, "code") : NULL,
    };

    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_2fa_disable(db_get_pool(), &cmd, c, &res);
    if (body) {
        csilk_json_free(body);
    }

    if (rc == 0 && res.code == 0) {
        jwt_middleware_invalidate_user(user_id);
        respond_ok_null(c);
    } else {
        respond_error(c, res.code ? res.code : 1002, res.message);
    }
}

void
api_auth_2fa_verify_login(csilk_ctx_t* c)
{
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    verify_2fa_login_cmd_t cmd = {
        .temp_token = csilk_json_get_string(body, "temp_token"),
        .code = csilk_json_get_string(body, "code"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_2fa_verify_login(db_get_pool(), &cmd, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else if (out_data) {
        respond_error_data(c, res.code ? res.code : 1002, res.message, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1002, res.message);
    }
}

void
api_auth_oauth_providers(csilk_ctx_t* c)
{
    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_oauth_providers(db_get_pool(), &out_data, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_auth_oauth_callback(csilk_ctx_t* c)
{
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Invalid JSON data");
        return;
    }

    const char* state = csilk_json_get_string(body, "state");
    if (!state || !state[0]) {
        state = csilk_ctx_get_query(c, "state");
    }

    oauth_callback_cmd_t cmd = {
        .provider = csilk_json_get_string(body, "provider"),
        .code = csilk_json_get_string(body, "code"),
        .state = state,
        .username = csilk_json_get_string(body, "username"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_oauth_callback(db_get_pool(), &cmd, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else if (out_data) {
        respond_error_data(c, res.code ? res.code : 1002, res.message, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1002, res.message);
    }
}

void
api_auth_mobile_biometric_register(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    mobile_biometric_register_cmd_t cmd = {
        .user_id = user_id,
        .device_id = csilk_json_get_string(body, "device_id"),
        .device_name = csilk_json_get_string(body, "device_name"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc =
        auth_usecase_mobile_biometric_register(db_get_pool(), &cmd, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1002, res.message);
    }
}

void
api_auth_mobile_refresh(csilk_ctx_t* c)
{
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    mobile_refresh_cmd_t cmd = {
        .device_id = csilk_json_get_string(body, "device_id"),
        .refresh_token = csilk_json_get_string(body, "refresh_token"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_mobile_refresh(db_get_pool(), &cmd, c, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1001, res.message);
    }
}

void
api_auth_mobile_biometric_revoke(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    const char*   device_id = body ? csilk_json_get_string(body, "device_id") : NULL;

    mobile_biometric_revoke_cmd_t cmd = {
        .user_id = user_id,
        .device_id = device_id,
    };

    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_mobile_biometric_revoke(db_get_pool(), &cmd, &res);
    if (body) {
        csilk_json_free(body);
    }

    if (rc == 0 && res.code == 0) {
        respond_ok(c, NULL);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_auth_device_ticket_create(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_device_ticket_create(db_get_pool(), user_id, &out_data, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_auth_device_ticket_exchange(csilk_ctx_t* c)
{
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    device_ticket_exchange_cmd_t cmd = {
        .ticket = csilk_json_get_string(body, "ticket"),
        .device_id = csilk_json_get_string(body, "device_id"),
        .device_name = csilk_json_get_string(body, "device_name"),
        .platform = csilk_json_get_string(body, "platform"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int rc = auth_usecase_device_ticket_exchange(db_get_pool(), &cmd, c, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1001, res.message);
    }
}

void
api_auth_refresh(csilk_ctx_t* c)
{
    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    mobile_refresh_cmd_t cmd = {
        .device_id = csilk_json_get_string(body, "device_id"),
        .refresh_token = csilk_json_get_string(body, "refresh_token"),
    };

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_refresh(db_get_pool(), &cmd, c, &out_data, &res);
    csilk_json_free(body);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 1001, res.message);
    }
}

void
api_auth_devices_list(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    csilk_json_t*         out_data = NULL;
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_devices_list(db_get_pool(), user_id, &out_data, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok(c, out_data);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
api_auth_device_revoke(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id <= 0) {
        return;
    }

    int64_t id = parse_query_int_strict(csilk_ctx_get_param(c, "id"), -1);
    if (id <= 0) {
        respond_bad_request(c, "Missing or invalid id");
        return;
    }

    device_revoke_cmd_t cmd = {.user_id = user_id, .device_session_id = id};
    auth_usecase_result_t res = {0};
    int                   rc = auth_usecase_device_revoke(db_get_pool(), &cmd, &res);

    if (rc == 0 && res.code == 0) {
        respond_ok_null(c);
    } else {
        respond_error(c, res.code ? res.code : 500, res.message);
    }
}

void
register_auth_routes(csilk_app_t* app)
{
    csilk_app_post_ext(app,
                       "/api/auth/register",
                       api_auth_register,
                       "register_req_t",
                       "token_resp_t",
                       "Register admin",
                       "Create the first admin user (only allowed before system initialization)");
    csilk_app_post_ext(app,
                       "/api/auth/login",
                       api_auth_login,
                       "login_req_t",
                       "token_resp_t",
                       "Login",
                       "Authenticate with username and RSA-encrypted password, returns JWT token");
    csilk_app_get_ext(app,
                      "/api/auth/public-key",
                      api_auth_public_key,
                      NULL,
                      NULL,
                      "Get public key",
                      "Returns the RSA public key PEM for client-side password encryption");
    csilk_app_get_ext(app,
                      "/api/auth/me",
                      api_auth_me,
                      NULL,
                      "user_resp_t",
                      "Get current user profile",
                      "Returns the authenticated user's profile");
    csilk_app_post_ext(app,
                       "/api/auth/logout",
                       api_auth_logout,
                       NULL,
                       NULL,
                       "Logout",
                       "Revoke current user tokens on server side by incrementing token_version");
    csilk_app_put_ext(app,
                      "/api/auth/password",
                      api_auth_change_password,
                      "change_pwd_req_t",
                      NULL,
                      "Change password",
                      "Update the current user's password using encrypted old/new values");
    csilk_app_get_ext(app,
                      "/api/auth/2fa/status",
                      api_auth_2fa_status,
                      NULL,
                      NULL,
                      "Get 2FA status",
                      "Check if TOTP 2FA is enabled for current user");
    csilk_app_post_ext(app,
                       "/api/auth/2fa/setup",
                       api_auth_2fa_setup,
                       NULL,
                       NULL,
                       "Setup 2FA",
                       "Generate a new TOTP secret and OTPAuth URL");
    csilk_app_post_ext(app,
                       "/api/auth/2fa/enable",
                       api_auth_2fa_enable,
                       NULL,
                       NULL,
                       "Enable 2FA",
                       "Verify code and enable TOTP 2FA, returns backup codes");
    csilk_app_post_ext(app,
                       "/api/auth/2fa/disable",
                       api_auth_2fa_disable,
                       NULL,
                       NULL,
                       "Disable 2FA",
                       "Disable TOTP 2FA for current user");
    csilk_app_post_ext(app,
                       "/api/auth/2fa/verify-login",
                       api_auth_2fa_verify_login,
                       NULL,
                       NULL,
                       "Verify 2FA login",
                       "Verify TOTP code or backup code with temp token to complete login");
    csilk_app_get_ext(app,
                      "/api/auth/oauth/providers",
                      api_auth_oauth_providers,
                      NULL,
                      NULL,
                      "Get OAuth providers",
                      "Returns list of active OAuth2 / OIDC providers");
    csilk_app_post_ext(app,
                       "/api/auth/oauth/callback",
                       api_auth_oauth_callback,
                       NULL,
                       NULL,
                       "OAuth callback",
                       "Exchange code for token and authenticate/provision user");
    csilk_app_post_ext(app,
                       "/api/auth/mobile/biometric/register",
                       api_auth_mobile_biometric_register,
                       NULL,
                       NULL,
                       "Register mobile biometric refresh token",
                       "Issue a 30-day device-bound refresh token for mobile biometric unlock");
    csilk_app_post_ext(app,
                       "/api/auth/mobile/refresh",
                       api_auth_mobile_refresh,
                       NULL,
                       NULL,
                       "Refresh mobile JWT token",
                       "Rotate mobile refresh token and issue a fresh 24-hour JWT access token");
    csilk_app_post_ext(app,
                       "/api/auth/mobile/biometric/revoke",
                       api_auth_mobile_biometric_revoke,
                       NULL,
                       NULL,
                       "Revoke mobile biometric refresh token",
                       "Revoke biometric refresh token(s) for current device or all user devices");

    /* Cross-device (Web <-> Tauri desktop) session sharing */
    csilk_app_post_ext(app,
                       "/api/auth/device-ticket",
                       api_auth_device_ticket_create,
                       NULL,
                       NULL,
                       "Create one-time device login ticket",
                       "Issue a 60s single-use ticket for passwordless login on another client");
    csilk_app_post_ext(app,
                       "/api/auth/device-ticket/exchange",
                       api_auth_device_ticket_exchange,
                       NULL,
                       NULL,
                       "Exchange device login ticket",
                       "Redeem a one-time ticket for JWT and device-bound refresh token");
    csilk_app_post_ext(app,
                       "/api/auth/refresh",
                       api_auth_refresh,
                       NULL,
                       NULL,
                       "Refresh access token",
                       "Rotate a device-bound refresh token and issue a fresh JWT");
    csilk_app_get_ext(app,
                      "/api/auth/devices",
                      api_auth_devices_list,
                      NULL,
                      NULL,
                      "List device sessions",
                      "List active device-bound refresh sessions for the current user");
    csilk_app_delete_ext(app,
                         "/api/auth/devices/:id",
                         api_auth_device_revoke,
                         NULL,
                         NULL,
                         "Revoke device session",
                         "Revoke one device session without affecting other devices");
}
