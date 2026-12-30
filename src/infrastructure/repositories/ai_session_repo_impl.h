#pragma once

/**
 * @file ai_session_repo_impl.h
 * @brief Infrastructure-layer AI session repository implementation header
 *
 * Implementation-side companion of the domain contract in domain/ai/repository.h.
 * Application (use case) code must include the DOMAIN header instead; this
 * header exists for infrastructure-internal callers and backend developers.
 */

#include "domain/ai/repository.h"

#include "csilk/csilk.h"
#include <stdint.h>