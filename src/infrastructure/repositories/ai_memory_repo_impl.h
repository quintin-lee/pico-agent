/**
 * @file ai_memory_repo_impl.h
 * @brief AI long-term memory and vector sync Outbox repository interface
 *
 * Implementation-side companion of the memory contracts in domain/ai/repository.h.
 * Application (use case) code must include the DOMAIN header instead; this
 * header exists for infrastructure-internal callers and backend developers.
 */
#pragma once
#include "domain/ai/repository.h"

#include "common/pool_fwd.h"

#include "csilk/csilk.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
}
#endif