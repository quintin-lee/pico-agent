#pragma once
#include "csilk/csilk.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Roughly estimate the token count of a text (~4 ASCII chars/token, ~1 CJK multibyte char/token)
 */
int ai_memory_estimate_tokens(const char* text);

/**
 * @brief Build a bounded context message array, retaining the newest history by token budget on top of the message-count sliding window
 */
csilk_json_t* ai_memory_build_messages_budgeted(const char*         system_prompt,
                                                const csilk_json_t* history_messages,
                                                const char*         user_prompt,
                                                int                 max_history,
                                                int                 max_tokens,
                                                const char*         summary_text,
                                                const char*         runtime_context);

/**
 * @brief Build the bounded context message array sent to the LLM
 *
 * Guarantees:
 * 1. Always includes the system prompt (first);
 * 2. If runtime_context is non-empty, injects it as a non-persistent dynamic context right after the system prompt;
 * 3. If summary_text is non-empty, injects it as a history summary system message;
 * 4. Takes a tail sliding window of history messages by max_history;
 * 5. Appends the current user_prompt (if non-empty).
 *
 * @param system_prompt system instruction prompt
 * @param history_messages conversation history message array
 * @param user_prompt current turn's user input (may be empty)
 * @param max_history maximum number of history messages to retain
 * @param summary_text history summary text (may be empty or NULL)
 * @param runtime_context dynamic runtime context for the current turn (e.g. page context, may be empty or NULL)
 * @return assembled messages JSON array (caller must csilk_json_free)
 */
csilk_json_t* ai_memory_build_messages_with_context(const char*         system_prompt,
                                                    const csilk_json_t* history_messages,
                                                    const char*         user_prompt,
                                                    int                 max_history,
                                                    const char*         summary_text,
                                                    const char*         runtime_context);

/**
 * @brief Build the bounded context message array sent to the LLM (compatibility entry without dynamic runtime context)
 */
csilk_json_t* ai_memory_build_messages(const char*         system_prompt,
                                       const csilk_json_t* history_messages,
                                       const char*         user_prompt,
                                       int                 max_history,
                                       const char*         summary_text);

#ifdef __cplusplus
}
#endif
