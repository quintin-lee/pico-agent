/**
 * @file loop.c
 * @brief AI Runtime Agent loop - thin re-export / compatibility entry.
 *
 * Core implementation has been split into four single-responsibility modules:
 *   - loop_env.c          environment setup/cleanup, streaming bridge, skill prompt, trace settlement
 *   - loop_safety.c       tool result truncation, untrusted content safety wrapping, safety instructions
 *   - loop_dispatch.c     parallel/serial tool dispatch, policy evaluation, deduplication
 *   - loop_convergence.c  main loop state machine, budget convergence, partial text persistence, sync entry
 *
 * This file only keeps public API re-export declarations (exposed by loop.h),
 * plus the CMake GLOB_RECURSE constraint requiring at least one .c file in the runtime directory.
 */
#include "services/ai/runtime/loop.h"

/*
 * All function implementations have moved to the modules above.
 * CMake GLOB_RECURSE ("src/" *.c) automatically compiles loop_env.c / loop_safety.c / loop_dispatch.c / loop_convergence.c.
 * This file serves as a compilation unit placeholder and re-export safeguard (ensuring symbols in loop.h resolve for the linker).
 */
