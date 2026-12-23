/**
 * @file ai_trace.c
 * @brief AI conversation full-chain tracing (Trace), performance metrics and cost auditing implementation
 *
 * Implements streaming text aggregation and token counting, mixed Chinese/English token heuristic estimation,
 * monotonic-clock latency and TTFT measurement, tool call span recording and heap resource release.
 */

#include "common/ai_trace.h"
#include "common/db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/**
 * @brief Initialize the AI trace context
 *
 * @param[out] t trace struct pointer
 * @param[in] user_id user ID
 * @param[in] session_id session ID
 */
void
ai_trace_init(ai_trace_t* t, int64_t user_id, int64_t session_id)
{
    if (!t) {
        return;
    }
    memset(t, 0, sizeof(*t));
    t->user_id = user_id;
    t->session_id = session_id;
    t->input_messages = strdup("[]");
    t->output_len = 0;
    t->output_content = (char*)malloc(1024);
    if (t->output_content) {
        t->output_cap = 1024;
        t->output_content[0] = '\0';
    } else {
        t->output_cap = 0;
    }
    t->system_prompt = strdup("");
    t->error_message = strdup("");
    t->metadata = strdup("{}");
    snprintf(t->tool_spans, sizeof(t->tool_spans), "[]");
    snprintf(t->status, sizeof(t->status), "ok");
    clock_gettime(CLOCK_MONOTONIC, &t->t_start);
    struct timespec wall_ts;
    if (clock_gettime(CLOCK_REALTIME, &wall_ts) == 0) {
        t->start_unix_ns = (int64_t)wall_ts.tv_sec * 1000000000LL + (int64_t)wall_ts.tv_nsec;
    }
}

/**
 * @brief Record a single tool call span (Span)
 *
 * @param[in,out] t trace context
 * @param[in] name tool name
 * @param[in] latency_ms execution time (milliseconds)
 * @param[in] bytes returned result size in bytes
 * @param[in] ok execution status (1 success, 0 failure)
 */
void
ai_trace_add_tool_span(ai_trace_t* t, const char* name, long latency_ms, size_t bytes, int ok)
{
    if (!t || !name) {
        return;
    }
    /* Serialize the tool name via JSON to safely escape quotes/control characters that would break the JSON structure */
    csilk_json_t* entry_obj = csilk_json_object();
    if (!entry_obj) {
        return;
    }
    csilk_json_add_string(entry_obj, "name", name);
    csilk_json_add_int(entry_obj, "latency_ms", latency_ms);
    csilk_json_add_number(entry_obj, "bytes", (double)bytes);
    csilk_json_add_int(entry_obj, "ok", ok ? 1 : 0);

    size_t slen = 0;
    char*  entry = csilk_json_serialize(entry_obj, &slen);
    csilk_json_free(entry_obj);
    if (!entry || slen == 0) {
        free(entry);
        return;
    }

    size_t cur = strnlen(t->tool_spans, sizeof(t->tool_spans));
    if (cur < 2 || t->tool_spans[0] != '[' || t->tool_spans[cur - 1] != ']') {
        snprintf(t->tool_spans, sizeof(t->tool_spans), "[]");
        cur = 2;
    }

    const char* sep = (cur <= 2) ? "" : ","; /* The first element needs no leading comma */
    size_t      sep_len = strlen(sep);
    /* pos is the index of the trailing ']'; append ",entry]" + '\0' */
    size_t pos = cur - 1;
    if (slen > sizeof(t->tool_spans) - pos - sep_len - 2) {
        free(entry);
        return;
    }
    t->tool_spans[pos] = '\0';
    int written = snprintf(t->tool_spans + pos, sizeof(t->tool_spans) - pos, "%s%s]", sep, entry);
    (void)written;
    free(entry);
}

/**
 * @brief Set provider and model
 *
 * @param[in,out] t trace struct
 * @param[in] provider provider
 * @param[in] model model name
 */
void
ai_trace_set_provider(ai_trace_t* t, const char* provider, const char* model)
{
    if (!t) {
        return;
    }
    snprintf(t->provider, sizeof(t->provider), "%s", provider ? provider : "");
    snprintf(t->model, sizeof(t->model), "%s", model ? model : "");
}

/**
 * @brief Set model hyperparameters
 *
 * @param[in,out] t trace struct
 * @param[in] temperature sampling temperature
 * @param[in] max_tokens maximum tokens
 * @param[in] top_p nucleus sampling
 */
void
ai_trace_set_params(ai_trace_t* t, double temperature, int max_tokens, double top_p)
{
    if (!t) {
        return;
    }
    t->temperature = temperature;
    t->max_tokens = max_tokens;
    t->top_p = top_p;
}

/**
 * @brief Set the effective price per million tokens (USD)
 *
 * @param[in,out] t trace struct
 * @param[in] in_per_m input price (USD per million tokens)
 * @param[in] out_per_m output price (USD per million tokens)
 */
void
ai_trace_set_price(ai_trace_t* t, double in_per_m, double out_per_m)
{
    if (!t) {
        return;
    }
    t->price_in_per_m = in_per_m;
    t->price_out_per_m = out_per_m;
}

/**
 * @brief Set the system prompt
 *
 * @param[in,out] t trace struct
 * @param[in] prompt prompt text
 */
void
ai_trace_set_system_prompt(ai_trace_t* t, const char* prompt)
{
    if (!t) {
        return;
    }
    free(t->system_prompt);
    t->system_prompt = strdup(prompt ? prompt : "");
}

/**
 * @brief Serialize and store the message list
 *
 * @param[in,out] t trace struct
 * @param[in] messages_array JSON array of messages
 */
void
ai_trace_serialize_messages(ai_trace_t* t, csilk_json_t* messages_array)
{
    if (!t) {
        return;
    }
    free(t->input_messages);
    size_t slen = 0;
    char*  s = messages_array ? csilk_json_serialize(messages_array, &slen) : NULL;
    t->input_messages = s ? s : strdup("[]");
}

/**
 * @brief Append streaming output content
 *
 * @param[in,out] t trace struct
 * @param[in] chunk output fragment
 */
void
ai_trace_append_output(ai_trace_t* t, const char* chunk)
{
    if (!t || !chunk || !chunk[0]) {
        return;
    }
    size_t clen = strlen(chunk);
    size_t required = t->output_len + clen + 1;

    if (!t->output_content || required > t->output_cap) {
        size_t new_cap = t->output_cap ? (t->output_cap * 2) : 1024;
        while (new_cap < required) {
            new_cap *= 2;
        }
        char* buf = (char*)realloc(t->output_content, new_cap);
        if (!buf) {
            return;
        }
        t->output_content = buf;
        t->output_cap = new_cap;
    }

    memcpy(t->output_content + t->output_len, chunk, clen);
    t->output_len += clen;
    t->output_content[t->output_len] = '\0';
    t->accumulated_len = (long)t->output_len;
}

/**
 * @brief Record the time to first token (TTFT)
 *
 * @param[in,out] t trace struct
 */
void
ai_trace_record_first_token(ai_trace_t* t)
{
    if (!t) {
        return;
    }
    if (!t->has_first_token) {
        clock_gettime(CLOCK_MONOTONIC, &t->t_first_token);
        t->has_first_token = 1;
        t->first_token_ms = (t->t_first_token.tv_sec - t->t_start.tv_sec) * 1000 +
                            (t->t_first_token.tv_nsec - t->t_start.tv_nsec) / 1000000;
    }
}

/**
 * @brief Heuristically estimate the number of tokens in a text
 *
 * @param[in] text text to estimate
 * @return int estimated token count
 */
int
ai_estimate_tokens_from_text(const char* text)
{
    if (!text || !*text) {
        return 0;
    }
    size_t char_count = 0;
    size_t ascii_count = 0;
    size_t cjk_count = 0;
    size_t i = 0;

    while (text[i] != '\0') {
        unsigned char c = (unsigned char)text[i];
        if ((c & 0x80) == 0) {
            ascii_count++;
            i += 1;
        } else if ((c & 0xE0) == 0xC0) {
            cjk_count++;
            i += (text[i + 1] != '\0') ? 2 : 1;
        } else if ((c & 0xF0) == 0xE0) {
            cjk_count++;
            i += (text[i + 1] != '\0' && text[i + 2] != '\0') ? 3 : 1;
        } else if ((c & 0xF8) == 0xF0) {
            cjk_count++;
            i += (text[i + 1] != '\0' && text[i + 2] != '\0' && text[i + 3] != '\0') ? 4 : 1;
        } else {
            ascii_count++;
            i += 1;
        }
        char_count++;
    }

    /* Standard heuristic: ~3.5 ASCII characters per token, ~1.2 tokens per CJK character */
    int estimated = (int)((double)ascii_count / 3.5 + (double)cjk_count * 1.2);
    if (estimated <= 0 && char_count > 0) {
        estimated = 1;
    }
    return estimated;
}

/**
 * @brief Compute tokens and cost
 *
 * @param[in,out] t trace struct
 * @param[in] prompt_tokens input tokens
 * @param[in] completion_tokens output tokens
 */
void
ai_trace_calculate_tokens_and_cost(ai_trace_t* t, int prompt_tokens, int completion_tokens)
{
    if (!t) {
        return;
    }
    if (prompt_tokens > 0) {
        t->prompt_tokens = prompt_tokens;
    } else {
        int  est_in = ai_estimate_tokens_from_text(t->input_messages);
        bool sys_already_in_msgs =
            (t->input_messages != NULL &&
             (strstr(t->input_messages, "\"role\":\"system\"") != NULL ||
              strstr(t->input_messages, "\"role\": \"system\"") != NULL));
        int est_sys = sys_already_in_msgs ? 0 : ai_estimate_tokens_from_text(t->system_prompt);
        t->prompt_tokens = est_in + est_sys + 8; /* Add conversation message wrapper overhead */
    }

    if (completion_tokens > 0) {
        t->completion_tokens = completion_tokens;
    } else {
        t->completion_tokens = ai_estimate_tokens_from_text(t->output_content);
    }

    t->total_tokens = t->prompt_tokens + t->completion_tokens;

    /* Price estimation (USD per 1M tokens): prefer the effective price injected into the trace (provider config /
     * default price table, see ai_trace_set_price); otherwise use the model/provider default table */
    double in_price_per_1m = 0.50;
    double out_price_per_1m = 1.50;

    if (t->price_in_per_m > 0.0 || t->price_out_per_m > 0.0) {
        in_price_per_1m = t->price_in_per_m;
        out_price_per_1m = t->price_out_per_m;
    } else if (strstr(t->provider, "ollama") || strstr(t->model, "ollama")) {
        /* Local Ollama (even when running qwen/deepseek etc.): no cloud cost is billed, must be checked before the cloud model table */
        in_price_per_1m = 0.0;
        out_price_per_1m = 0.0;
    } else if (strstr(t->model, "gpt-4o-mini") || strstr(t->model, "4o-mini")) {
        in_price_per_1m = 0.15;
        out_price_per_1m = 0.60;
    } else if (strstr(t->model, "gpt-4o") || strstr(t->model, "gpt-4")) {
        in_price_per_1m = 2.50;
        out_price_per_1m = 10.00;
    } else if (strstr(t->provider, "deepseek") || strstr(t->model, "deepseek")) {
        in_price_per_1m = 0.14;
        out_price_per_1m = 0.28;
    } else if (strstr(t->provider, "qwen") || strstr(t->model, "qwen")) {
        in_price_per_1m = 0.20;
        out_price_per_1m = 0.60;
    }

    /* Only use the default price table when the trace has no explicitly injected price (provider config / default table)
     * and the provider is not local Ollama, to avoid mistaking local Ollama for a cloud rate. */

    t->cost_usd = ((double)t->prompt_tokens * in_price_per_1m / 1000000.0) +
                  ((double)t->completion_tokens * out_price_per_1m / 1000000.0);
}

/**
 * @brief Finish tracing and compute total latency and generation rate
 *
 * @param[in,out] t trace struct
 * @param[in] status status ("ok"/"error")
 * @param[in] error error description
 */
void
ai_trace_finish(ai_trace_t* t, const char* status, const char* error)
{
    if (!t) {
        return;
    }
    clock_gettime(CLOCK_MONOTONIC, &t->t_end);
    struct timespec wall_ts;
    if (clock_gettime(CLOCK_REALTIME, &wall_ts) == 0) {
        t->end_unix_ns = (int64_t)wall_ts.tv_sec * 1000000000LL + (int64_t)wall_ts.tv_nsec;
    }
    snprintf(t->status, sizeof(t->status), "%s", status ? status : "ok");
    if (error && error[0]) {
        free(t->error_message);
        t->error_message = strdup(error);
    }
    t->latency_ms = (t->t_end.tv_sec - t->t_start.tv_sec) * 1000 +
                    (t->t_end.tv_nsec - t->t_start.tv_nsec) / 1000000;
    if (t->latency_ms < 0) {
        t->latency_ms = 0;
    }

    /* Compute generation rate tokens/s */
    if (t->completion_tokens > 0) {
        long gen_ms = (t->first_token_ms > 0 && t->latency_ms > t->first_token_ms)
                          ? (t->latency_ms - t->first_token_ms)
                          : t->latency_ms;
        if (gen_ms > 0) {
            t->tokens_per_sec = (double)t->completion_tokens / ((double)gen_ms / 1000.0);
        } else {
            t->tokens_per_sec = (double)t->completion_tokens;
        }
    } else if (t->total_tokens > 0 && t->latency_ms > 0) {
        t->tokens_per_sec = (double)t->total_tokens / ((double)t->latency_ms / 1000.0);
    }
}

/**
 * @brief Free heap memory inside a trace object
 *
 * @param[in,out] t trace struct
 */
void
ai_trace_free(ai_trace_t* t)
{
    if (!t) {
        return;
    }
    free(t->input_messages);
    free(t->output_content);
    free(t->system_prompt);
    free(t->error_message);
    free(t->metadata);
    memset(t, 0, sizeof(*t));
}
