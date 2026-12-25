#pragma once

#include "infrastructure/config/key_manager.h"

#include <stdbool.h>
#include <stddef.h>

#define KEY_MANAGER_PRIV_PEM_BUF_CAP 8192

bool key_manager_priv_copy_active_pub(char out_pub[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                     char out_kid[AUTH_KEY_KID_HEX_LEN + 1]);

int key_manager_priv_copy_priv_for_kid(const char* kid,
                                       char        out_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                       size_t*     out_priv_len);

void key_manager_priv_copy_priv_pair(char    active_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                     size_t* active_len,
                                     bool*   has_active,
                                     char    prev_priv[KEY_MANAGER_PRIV_PEM_BUF_CAP],
                                     size_t* prev_len,
                                     bool*   has_prev);
