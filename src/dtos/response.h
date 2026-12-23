#pragma once
#include <stdint.h>
#ifdef CSILK_HAS_OPENAPI
#include "csilk/openapi/reflect.h"
#else
#define CSILK_REGISTER_REFLECT(type, map)
#endif

/* Token response */
typedef struct {
    char   token[512];
    double expires_in;
} token_resp_t;
#define TOKEN_RESP_MAP(_)                                                                          \
    _(token_resp_t, token, CSILK_TYPE_STRING, sizeof(char[512]), 0, true, nullptr)                 \
    _(token_resp_t, expires_in, CSILK_TYPE_DOUBLE, sizeof(double), 0, false, nullptr)
CSILK_REGISTER_REFLECT(token_resp_t, TOKEN_RESP_MAP)

/* User response */
typedef struct {
    int64_t id;
    char    username[128];
    char    created_at[64];
} user_resp_t;
#define USER_RESP_MAP(_)                                                                           \
    _(user_resp_t, id, CSILK_TYPE_INT64, sizeof(int64_t), 0, false, nullptr)                       \
    _(user_resp_t, username, CSILK_TYPE_STRING, sizeof(char[128]), 0, true, nullptr)               \
    _(user_resp_t, created_at, CSILK_TYPE_STRING, sizeof(char[64]), 0, true, nullptr)
CSILK_REGISTER_REFLECT(user_resp_t, USER_RESP_MAP)
