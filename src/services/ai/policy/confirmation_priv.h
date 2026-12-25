#pragma once

#include "services/ai/policy/confirmation.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIRMATION_DEFAULT_TTL_SEC 300

bool confirmation_priv_compute_hmac_hex(const char* data,
                                        const char* secret,
                                        char*       out_hex,
                                        size_t      out_sz);

int confirmation_priv_generate_nonce_csprng(int64_t now, char* out, size_t out_size);

ai_confirmation_status_t confirmation_priv_consume_nonce_atomic(const char* tok_nonce,
                                                                int64_t     tok_uid,
                                                                int64_t     tok_exp,
                                                                int64_t     now);
