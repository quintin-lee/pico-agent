#ifndef PICO_AGENT_CODING_REVIEW_IMPACT_PLAN_H
#define PICO_AGENT_CODING_REVIEW_IMPACT_PLAN_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** True for lockfiles, manifests and documentation scaffolding. */
bool coding_review_diff_is_low_signal_file(const char* path);

/** Prefix hunk lines with their real old/new file line numbers. */
char* coding_review_annotate_diff(const char* diff);

/** Deterministic, bounded code-graph guided review impact plan. */
char* coding_review_render_impact_plan(const char* diff);

/**
 * @brief Build the end-to-end review prompt: instructions, explicit changed
 *        file checklist, impact plan and line-number annotated diff.
 * @param max_diff_bytes diff byte budget (<=0 uses 48000).
 */
char* coding_review_build_prompt(const char* diff,
                                 const char* title,
                                 const char* notes,
                                 size_t      max_diff_bytes);

#ifdef __cplusplus
}
#endif

#endif
