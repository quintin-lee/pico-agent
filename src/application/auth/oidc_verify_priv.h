#pragma once

#include <stddef.h>
#include <stdint.h>

int oidc_verify_priv_decode_b64url_alloc(const char* src, uint8_t** out_buf, size_t* out_len);

int oidc_verify_priv_jws_signature(const char* signing_input,
                                   size_t      signing_len,
                                   const char* sig_b64,
                                   const char* alg,
                                   const char* kid,
                                   const char* jwks_json);
