#pragma once
#include <stdint.h>
#ifdef CSILK_HAS_OPENAPI
#include "csilk/openapi/reflect.h"
#else
#define CSILK_REGISTER_REFLECT(type, map)
#endif

/* System setup request */
typedef struct {
    char username[128];
    char password_enc[512];
    char db_driver[64];
    char db_dsn[512];
} setup_req_t;
#define SETUP_REQ_MAP(_)                                                                           \
    _(setup_req_t, username, CSILK_TYPE_STRING, sizeof(char[128]), 0, true, nullptr)               \
    _(setup_req_t, password_enc, CSILK_TYPE_STRING, sizeof(char[512]), 0, true, nullptr)           \
    _(setup_req_t, db_driver, CSILK_TYPE_STRING, sizeof(char[64]), 0, true, nullptr)               \
    _(setup_req_t, db_dsn, CSILK_TYPE_STRING, sizeof(char[512]), 0, true, nullptr)
CSILK_REGISTER_REFLECT(setup_req_t, SETUP_REQ_MAP)

/* Auth requests */
typedef struct {
    char username[128];
    char password[128];
} register_req_t;
#define REGISTER_REQ_MAP(_)                                                                        \
    _(register_req_t, username, CSILK_TYPE_STRING, sizeof(char[128]), 0, true, nullptr)            \
    _(register_req_t, password, CSILK_TYPE_STRING, sizeof(char[128]), 0, true, nullptr)
CSILK_REGISTER_REFLECT(register_req_t, REGISTER_REQ_MAP)

typedef struct {
    char username[128];
    char password_enc[512];
} login_req_t;
#define LOGIN_REQ_MAP(_)                                                                           \
    _(login_req_t, username, CSILK_TYPE_STRING, sizeof(char[128]), 0, true, nullptr)               \
    _(login_req_t, password_enc, CSILK_TYPE_STRING, sizeof(char[512]), 0, true, nullptr)
CSILK_REGISTER_REFLECT(login_req_t, LOGIN_REQ_MAP)

typedef struct {
    char old_password_enc[512];
    char new_password_enc[512];
} change_pwd_req_t;
#define CHG_PWD_REQ_MAP(_)                                                                         \
    _(change_pwd_req_t, old_password_enc, CSILK_TYPE_STRING, sizeof(char[512]), 0, true, nullptr)  \
    _(change_pwd_req_t, new_password_enc, CSILK_TYPE_STRING, sizeof(char[512]), 0, true, nullptr)
CSILK_REGISTER_REFLECT(change_pwd_req_t, CHG_PWD_REQ_MAP)
