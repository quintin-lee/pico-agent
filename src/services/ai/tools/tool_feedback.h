#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Build a model-facing "path missing" message enriched with bounded
 *        "did you mean" suggestions derived from the nearest existing ancestor
 *        directory and the workspace root.
 *
 * @param workspace_root workspace root (may be NULL/empty)
 * @param requested_path path exactly as supplied by the model
 * @param base_message   leading error text (e.g. "file does not exist or is not a
 *                       regular file"); NULL falls back to "path does not exist"
 * @return heap string (caller frees)
 */
char* ai_tool_feedback_path_not_found(const char* workspace_root,
                                      const char* requested_path,
                                      const char* base_message);

/**
 * @brief Collect up to max_suggestions candidate paths similar to requested_path.
 *        Writes a comma-separated list into out. Returns the number of matches.
 */
int ai_tool_feedback_suggest_paths(const char* workspace_root,
                                   const char* requested_path,
                                   char*       out,
                                   size_t      out_sz,
                                   int         max_suggestions);

/**
 * @brief Build an "unknown tool" message with the closest registered tool name.
 */
char* ai_tool_feedback_unknown_tool(const char*        tool_name,
                                    const char* const* names,
                                    size_t             count);

/** Build the full serialized error JSON for an unknown tool call. */
char* ai_tool_feedback_unknown_tool_json(const char* tool_name);

#ifdef __cplusplus
}
#endif
