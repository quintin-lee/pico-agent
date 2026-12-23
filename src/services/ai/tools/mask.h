#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * AI data privacy redaction mode (strictly monotonically increasing: full < quantized < ratio_only).
 */
typedef enum {
    AI_PRIVACY_FULL = 0,       /**< full data (still enforces PII redaction and user_id removal) */
    AI_PRIVACY_QUANTIZED = 1,  /**< amount order-of-magnitude quantization (1 significant digit) */
    AI_PRIVACY_RATIO_ONLY = 2, /**< ratio-only mode (removes all absolute values, keeps only proportions and dimensionless metrics) */
} ai_privacy_mode_t;

ai_privacy_mode_t ai_privacy_mode_parse(const char* s);
const char*       ai_privacy_mode_to_string(ai_privacy_mode_t mode);
ai_privacy_mode_t ai_privacy_mode_from_env(void);
ai_privacy_mode_t ai_privacy_mode_effective(ai_privacy_mode_t env_mode,
                                            ai_privacy_mode_t cfg_mode,
                                            ai_privacy_mode_t req_mode);

/**
 * Whether to enable 'tiered amount redaction' mode.
 *
 * Tiered policy:
 *  - Identity identifiers (bank card / phone / ID card / email): always redacted (enabled by default).
 *  - Absolute amounts: kept by default; only when env var PICO_AGENT_AI_MASK_AMOUNTS=1 are
 *    amount-like numeric fields quantized to 1 significant digit (order of magnitude), preventing the LLM
 *    from handling exact balances.
 */
bool ai_mask_amounts_enabled(void);

/**
 * Redact identity PII in a piece of free text (in-place semantics: input and output equal length, masking preserves length).
 *
 * Covers:
 *  - Bank card numbers (13-19 digits, allowing 4-digit space/hyphen groups): keep last 4 digits
 *  - Mobile numbers (11 digits starting with 1[3-9]): keep first 3 + last 4
 *  - ID card numbers (18 digits, or 17 digits + X/x): keep first 6 + last 4
 *  - Email: keep first char of local part, mask the rest
 *
 * @param in     input text (NUL-terminated)
 * @param out    output buffer (NUL-terminated)
 * @param out_len output buffer capacity (recommended >= strlen(in)+1; truncated if insufficient)
 * Note: in and out may be the same memory (in == out is safe).
 */
void ai_mask_pii_text(const char* in, char* out, size_t out_len);

/**
 * Redact and re-serialize a single AI tool result JSON string.
 *
 * - Internal tools (propose_* / mcp:* etc.):
 *   enforce PII text redaction + key-name blacklist (drop user_id-like identity keys) + (in amount mode) numeric quantization.
 * - No-user-data / external content tools (get_current_time / calculate_date_range /
 *   web_search / fetch_webpage / list_skills / use_skill):
 *   returned unchanged to avoid corrupting URL/date structures.
 * - Non-JSON plain-text results (e.g. some MCP tools): fall back to full PII text redaction.
 *
 * If redaction made no changes, returns a byte-identical copy (strdup) of the input
 * to keep downstream JSON comparison / integration tests stable.
 *
 * @param tool_name tool name (mcp: prefix also accepted), NULL treated as a normal tool
 * @param raw_json  raw tool result (JSON or plain text), NULL returns NULL
 * @return string the caller must free
 */
char* ai_mask_tool_result(const char* tool_name, const char* raw_json);
char* ai_mask_tool_result_ex(const char*       tool_name,
                             const char*       raw_json,
                             ai_privacy_mode_t mode);

/**
 * Redact the structured context JSON injected into a workflow's LLM.
 *
 * Uses the same rules as ai_mask_tool_result (mandatory PII + optional amount quantization / ratio-only redaction),
 * plus: falls back to full PII text redaction when JSON parsing fails.
 *
 * @param workflow_id workflow identifier (for logging only, not part of policy dispatch)
 * @param json        structured context (may be "{}" / NULL)
 * @return string the caller must free
 */
char* ai_mask_workflow_context(const char* workflow_id, const char* json);
char* ai_mask_workflow_context_ex(const char*       workflow_id,
                                  const char*       json,
                                  ai_privacy_mode_t mode);

#ifdef __cplusplus
}
#endif
