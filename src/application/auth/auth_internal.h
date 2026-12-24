#pragma once

#include "application/auth/usecases.h"
#include "application/skill/usecases.h"
#include "common/config.h"
#include "common/db.h"
#include "common/http_safety.h"
#include "common/jwt.h"
#include "common/crypto/legacy_bcrypt.h"
#include "infrastructure/config/key_manager.h"
#include "csilk/core/primitives/codec.h"
#include "common/crypto/mf_totp.h"
#include "common/crypto/mf_totp_crypto.h"
#include "common/crypto/mf_bcrypt.h"
#include "csilk/crypto/cipher.h"
#include "csilk/crypto/crypto.h"
#include "csilk/csilk.h"
#include "csilk/drivers/cipher.h"
#include "domain/auth/entity.h"
#include "domain/auth/repository.h"
#include "domain/auth/rules.h"
#include "infrastructure/repositories/auth_repo_impl.h"
#include <curl/curl.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define PICO_AGENT_BCRYPT_COST MF_BCRYPT_DEFAULT_COST

void mf_auth_invalidate_user_jwt(int64_t user_id);
void mf_auth_store_bcrypt_hash(const char* password, char* out);
int  mf_auth_decrypt_password_if_needed(csilk_ctx_t* c,
                                        const char*  enc,
                                        const char*  plain,
                                        char*        out_buf,
                                        size_t       out_cap,
                                        const char** out_pwd,
                                        size_t*      out_len);
bool mf_auth_is_registration_allowed(void);
void mf_auth_seed_new_user_defaults(csilk_db_pool_t* db_pool, int64_t user_id);

void mf_auth_totp_replay_clear_user(csilk_db_pool_t* pool, int64_t user_id);

int mf_oauth_generate_random_token(char* out_buf, size_t out_cap);
int mf_oauth_pkce_s256_challenge(const char* verifier, char* out_challenge, size_t out_cap);

int mf_auth_oauth_exchange_github(const char* code,
                                  const char* code_verifier,
                                  char*       out_oauth_id,
                                  size_t      id_cap,
                                  char*       out_username,
                                  size_t      un_cap);
int mf_auth_oauth_exchange_oidc(const char* code,
                                const char* code_verifier,
                                const char* expected_nonce,
                                char*       out_oauth_id,
                                size_t      id_cap,
                                char*       out_username,
                                size_t      un_cap);

int mf_auth_oidc_http_request(const char*        url,
                              const char*        post_body,
                              struct curl_slist* extra_headers,
                              bool               allow_local,
                              char**             out_body);
