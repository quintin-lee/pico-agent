#pragma once

#include "csilk/csilk.h"
#include "domain/auth/entity.h"
#include <string.h>

static inline csilk_json_t*
usecases_admin_priv_user_to_summary_json(const mf_user_t* u)
{
    const char*   role = (u->role[0]) ? u->role : "user";
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_number(obj, "id", (double)u->id);
    csilk_json_add_string(obj, "username", u->username);
    csilk_json_add_string(obj, "role", role);
    csilk_json_add_bool(obj, "is_admin", strcmp(role, "admin") == 0);
    csilk_json_add_bool(obj, "disabled", u->disabled);
    csilk_json_add_bool(obj, "totp_enabled", u->totp_enabled);
    csilk_json_add_string(obj, "oauth_provider", u->oauth_provider);
    csilk_json_add_string(obj, "created_at", u->created_at);
    return obj;
}
