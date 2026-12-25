#include "interfaces/http/controllers/auth_controller.h"
#include "application/auth/usecases.h"
#include "interfaces/http/middlewares/jwt_middleware.h"
#include "common/response.h"
#include "common/ctx.h"
#include "common/db.h"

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
        .device_id = csilk_json_get_string(body, "device_id"),
        .device_name = csilk_json_get_string(body, "device_name"),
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
