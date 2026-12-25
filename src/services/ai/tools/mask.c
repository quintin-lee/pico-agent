#include "services/ai/tools/mask.h"
#include "services/ai/tools/mask_priv.h"
#include "csilk/csilk.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* --------------------------------------------------------------------------
 * PII text redaction (equal-length masking)
 * -------------------------------------------------------------------------- */

/* Email: keep first char of local part, mask the rest (including domain after @) */
static void
mask_emails(char* s, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (s[i] != '@') {
            continue;
        }
        /* Walk backwards over the local part */
        size_t j = i;
        while (j > 0 && (isalnum((unsigned char)s[j - 1]) || s[j - 1] == '.' || s[j - 1] == '_' ||
                         s[j - 1] == '%' || s[j - 1] == '+' || s[j - 1] == '-')) {
            --j;
        }
        if (i - j < 2) {
            continue; /* Require at least 2 characters to classify as an email */
        }
        /* First character after '@' must be alphanumeric */
        if (i + 1 < len && !isalnum((unsigned char)s[i + 1])) {
            continue;
        }
        for (size_t k = j + 1; k < i; ++k) {
            s[k] = '*';
        }
    }
}

/* Digit strings: bank card / phone / ID card (equal-length masking, preserves length) */
static void
mask_digit_runs(char* s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        if (!isdigit((unsigned char)s[i])) {
            ++i;
            continue;
        }
        /* Collect digit groups: allow space / hyphen as group separators, decimal point is not a separator */
        size_t start = i;
        int    groups[8];
        int    group_count = 0;
        int    digits = 0;
        for (;;) {
            if (i < len && isdigit((unsigned char)s[i])) {
                int group_len = 0;
                while (i < len && isdigit((unsigned char)s[i])) {
                    ++i;
                    ++group_len;
                    ++digits;
                }
                if (group_count < 8) {
                    groups[group_count] = group_len;
                }
                ++group_count;
            }
            /* Group separator: only counts when followed immediately by a digit group */
            if (i < len && (s[i] == ' ' || s[i] == '-') && i + 1 < len &&
                isdigit((unsigned char)s[i + 1])) {
                ++i;
                continue;
            }
            break;
        }
        size_t span = i - start;

        int    g = group_count;
        size_t d = (size_t)digits;

        /* Classification (priority: ID card > phone > bank card) */
        bool has_x = false;
        if (i < len && (s[i] == 'X' || s[i] == 'x')) {
            has_x = true;
        }
        bool is_id = (g == 1 && d == 18) || (g == 1 && d == 17 && has_x);
        bool is_phone = (g == 1 && d == 11 && s[start] == '1' && start + 1 < len &&
                         s[start + 1] >= '3' && s[start + 1] <= '9');
        bool is_card = false;
        if (!is_id && !is_phone && d >= 13 && d <= 19) {
            if (g == 1) {
                is_card = true;
            } else if (g >= 4) {
                is_card = true;
                for (int k = 0; k < g; ++k) {
                    if (groups[k] != 4) {
                        is_card = false;
                        break;
                    }
                }
            }
        }

        if (is_id || is_phone || is_card) {
            int keep_head, keep_tail;
            if (is_id) {
                keep_head = 6;
                keep_tail = 4;
            } else if (is_phone) {
                keep_head = 3;
                keep_tail = 4;
            } else {
                keep_head = 0;
                keep_tail = 4;
            }
            int visible = (int)d + (is_id && has_x ? 1 : 0); /* Number of characters that can be masked */
            int lo = keep_head;
            int hi = visible - keep_tail;
            if (hi < lo) {
                hi = lo;
            }
            int idx = 0;
            for (size_t p = start; p < start + span && p < len; ++p) {
                bool is_maskable = isdigit((unsigned char)s[p]);
                if (is_id && has_x && idx == (int)d) {
                    is_maskable = (s[p] == 'X' || s[p] == 'x');
                }
                if (is_maskable) {
                    if (idx >= lo && idx < hi) {
                        s[p] = '*';
                    }
                    ++idx;
                }
            }
            if (has_x && is_id) {
                ++i; /* X/x is part of the number */
            }
        }
        if (i == start) {
            ++i;
        }
    }
}

void
ai_mask_pii_text(const char* in, char* out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    if (!in) {
        out[0] = '\0';
        return;
    }
    size_t n = strlen(in);
    if (n + 1 > out_len) {
        n = out_len - 1;
    }
    memmove(out, in, n);
    out[n] = '\0';
    mask_emails(out, n);
    mask_digit_runs(out, n);
}

/* --------------------------------------------------------------------------
 * Public interfaces
 * -------------------------------------------------------------------------- */

ai_privacy_mode_t
ai_privacy_mode_parse(const char* s)
{
    if (!s || !s[0]) {
        return AI_PRIVACY_FULL;
    }
    if (strcasecmp(s, "ratio_only") == 0 || strcasecmp(s, "ratio") == 0) {
        return AI_PRIVACY_RATIO_ONLY;
    }
    if (strcasecmp(s, "quantized") == 0 || strcmp(s, "1") == 0) {
        return AI_PRIVACY_QUANTIZED;
    }
    return AI_PRIVACY_FULL;
}

const char*
ai_privacy_mode_to_string(ai_privacy_mode_t mode)
{
    switch (mode) {
        case AI_PRIVACY_RATIO_ONLY:
            return "ratio_only";
        case AI_PRIVACY_QUANTIZED:
            return "quantized";
        default:
            return "full";
    }
}

ai_privacy_mode_t
ai_privacy_mode_from_env(void)
{
    const char* pmode = getenv("PICO_AGENT_AI_PRIVACY_MODE");
    if (pmode && pmode[0]) {
        return ai_privacy_mode_parse(pmode);
    }
    const char* v = getenv("PICO_AGENT_AI_MASK_AMOUNTS");
    if (v && strcmp(v, "1") == 0) {
        return AI_PRIVACY_QUANTIZED;
    }
    return AI_PRIVACY_FULL;
}

ai_privacy_mode_t
ai_privacy_mode_effective(ai_privacy_mode_t env_mode,
                          ai_privacy_mode_t cfg_mode,
                          ai_privacy_mode_t req_mode)
{
    ai_privacy_mode_t m = env_mode;
    if ((int)cfg_mode > (int)m) {
        m = cfg_mode;
    }
    if ((int)req_mode > (int)m) {
        m = req_mode;
    }
    return m;
}

static bool
is_skip_tool(const char* tool_name, ai_privacy_mode_t mode)
{
    if (!tool_name || tool_name[0] == '\0') {
        return false;
    }
    static const char* skip[] = {
        "get_current_time",
        "calculate_date_range",
        "web_search",
        "fetch_webpage",
        "list_skills",
        "use_skill",
    };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); ++i) {
        if (strcmp(tool_name, skip[i]) == 0) {
            return true;
        }
    }
    if (mode == AI_PRIVACY_RATIO_ONLY) {
        if (strcmp(tool_name, "calculate_compound_interest") == 0 ||
            strcmp(tool_name, "calculate_loan_repayment") == 0) {
            return true;
        }
    }
    return false;
}

bool
ai_mask_amounts_enabled(void)
{
    return ai_privacy_mode_from_env() >= AI_PRIVACY_QUANTIZED;
}

static char*
mask_json_or_text(const char* raw, ai_privacy_mode_t mode)
{
    if (!raw) {
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(raw);
    if (parsed) {
        bool          changed = false;
        csilk_json_t* masked = mask_priv_mask_node(parsed, NULL, mode, &changed);
        if (!masked) {
            csilk_json_free(parsed);
            return NULL;
        }
        /* Serialization must complete before free(parsed): out's keys borrow parsed memory,
         * freeing early leaves key names dangling and serialize returns NULL. */
        size_t len = 0;
        char*  out = csilk_json_serialize(masked, &len);
        csilk_json_free(masked);
        csilk_json_free(parsed);
        if (!out) {
            return NULL;
        }
        /* No changes made -> return a byte-identical copy to avoid downstream JSON comparison drift */
        if (!changed) {
            free(out);
            return strdup(raw);
        }
        return out;
    }
    /* Non-JSON (plain text / MCP raw return) -> full PII redaction */
    size_t len = strlen(raw);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    ai_mask_pii_text(raw, out, len + 1);
    return out;
}

char*
ai_mask_tool_result_ex(const char* tool_name, const char* raw_json, ai_privacy_mode_t mode)
{
    if (!raw_json) {
        return NULL;
    }
    if (is_skip_tool(tool_name, mode)) {
        return strdup(raw_json);
    }
    return mask_json_or_text(raw_json, mode);
}

char*
ai_mask_tool_result(const char* tool_name, const char* raw_json)
{
    return ai_mask_tool_result_ex(tool_name, raw_json, ai_privacy_mode_from_env());
}

char*
ai_mask_workflow_context_ex(const char* workflow_id, const char* json, ai_privacy_mode_t mode)
{
    (void)workflow_id;
    if (!json) {
        return NULL;
    }
    return mask_json_or_text(json, mode);
}

char*
ai_mask_workflow_context(const char* workflow_id, const char* json)
{
    return ai_mask_workflow_context_ex(workflow_id, json, ai_privacy_mode_from_env());
}
