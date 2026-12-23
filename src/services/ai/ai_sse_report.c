#include "services/ai/ai_service_internal.h"
#include "services/ai/memory/user_memory.h"
#include "services/ai/model/provider.h"
#include "common/http_safety.h"

static csilk_json_t*
ai_sse_strip_scratch_arrays(const csilk_json_t* val, int depth)
{
    if (!val) {
        return NULL;
    }
    if (depth > 4 || !csilk_json_is_object(val)) {
        return csilk_json_copy(val);
    }
    csilk_json_t* out = csilk_json_object();
    if (!out) {
        return NULL;
    }
    size_t n = csilk_json_object_size(val);
    for (size_t i = 0; i < n; i++) {
        const char*   k = csilk_json_object_key(val, i);
        csilk_json_t* child = csilk_json_object_val(val, i);
        if (!k || !child) {
            continue;
        }
        if (csilk_json_is_array(child) &&
            (strcmp(k, "recent") == 0 || strcmp(k, "tx_recent") == 0 ||
             strcmp(k, "grouped") == 0)) {
            continue;
        }
        csilk_json_add_object(out, k, ai_sse_strip_scratch_arrays(child, depth + 1));
    }
    return out;
}

static char*
ai_sse_compact_workflow_json(const char* raw_json)
{
    if (!raw_json || !raw_json[0]) {
        return NULL;
    }
    csilk_json_t* parsed = csilk_json_parse(raw_json);
    if (!parsed) {
        return NULL;
    }
    if (!csilk_json_is_object(parsed)) {
        csilk_json_free(parsed);
        return NULL;
    }
    csilk_json_t* stripped = ai_sse_strip_scratch_arrays(parsed, 0);
    csilk_json_free(parsed);
    if (!stripped) {
        return NULL;
    }
    char* compact = csilk_json_serialize(stripped, NULL);
    csilk_json_free(stripped);
    return compact;
}

static size_t
ai_sse_utf8_clamp_len(const char* s, size_t max_bytes)
{
    if (!s) {
        return 0;
    }
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return len;
    }
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) {
        cut--;
    }
    if (cut < max_bytes && ((unsigned char)s[cut] & 0x80) != 0) {
        unsigned char lead = (unsigned char)s[cut];
        size_t        seq = 1;
        if ((lead & 0xE0) == 0xC0) {
            seq = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            seq = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            seq = 4;
        }
        if (cut + seq > max_bytes) {
            return cut;
        }
    }
    return cut;
}

int
ai_service_stream_report(csilk_ctx_t* c,
                         int64_t      user_id,
                         int64_t      session_id,
                         const char*  workflow_title,
                         const char*  structured_data_json,
                         const char*  user_prompt)
{
    return ai_service_stream_report_ex(
        c, user_id, session_id, workflow_title, structured_data_json, user_prompt, NULL, NULL);
}

int
ai_service_stream_report_ex(csilk_ctx_t*   c,
                            int64_t        user_id,
                            int64_t        session_id,
                            const char*    workflow_title,
                            const char*    structured_data_json,
                            const char*    user_prompt,
                            const char*    req_privacy_mode,
                            volatile bool* cancel_token)
{
    ai_config_t* cfg = ai_config_acquire();
    if (!cfg || !cfg->default_provider[0] || !cfg->default_model[0]) {
        ai_config_release(cfg);
        return 0; /* Unconfigured -> caller may fall back to template report */
    }
    ai_provider_t* prov = ai_config_find_provider(cfg, cfg->default_provider);
    char           key_chk[512] = {0};
    bool           has_key =
        (prov && ai_provider_resolve_api_key(prov, key_chk, sizeof(key_chk)) == 0);
    explicit_bzero(key_chk, sizeof(key_chk));
    const char* dname = prov ? ai_provider_resolve_driver(prov) : "";
    if (!prov || (!has_key && strcmp(dname, "ollama") != 0)) {
        ai_config_release(cfg);
        return 0; /* Unconfigured fallback available -> caller may fall back to template report */
    }
    if (prov->base_url[0]) {
        char url_buf[512];
        snprintf(url_buf, sizeof(url_buf), "%s", prov->base_url);
        if (mf_http_validate_and_resolve_url(url_buf,
                                             sizeof(url_buf),
                                             ai_provider_allow_local(dname),
                                             mf_http_env_has_proxy(),
                                             NULL,
                                             0) != 0) {
            ai_config_release(cfg);
            return 0;
        }
    }

    ai_privacy_mode_t effective_mode =
        ai_privacy_mode_effective(ai_privacy_mode_from_env(),
                                  ai_privacy_mode_parse(cfg->privacy_mode),
                                  ai_privacy_mode_parse(req_privacy_mode));

    const char* sys_prompt =
        (effective_mode == AI_PRIVACY_RATIO_ONLY)
            ? "You are a rigorous data analysis report assistant executing an automated workflow (ratio-only privacy mode:"
              " RATIO_ONLY)\n"
              "[Strict Rules for Ratio-Only Redaction and Anti-Fabrication (Highest Priority)]\n"
              "1. All real absolute values have been stripped from the current system; the JSON context contains only proportions and ratios.\n"
              "2. Never guess, reverse-engineer or fabricate any absolute value; all analysis, tables and Mermaid "
              "charts must use percentages (%) only.\n"
              "3. If a data item is an empty array or has no records, state honestly 'No relevant data currently available' and never invent sample data.\n"
              "4. Use clean, well-structured Markdown to output the diagnostic review and 3 ratio-based optimization recommendations."
            : "You are a rigorous data analysis report assistant executing an automated workflow.\n"
              "[Strict Rules for Truthfulness and Anti-Fabrication (Highest Priority)]\n"
              "1. "
              "Strictly based on real data: every number, name, category, date and ratio in the report must be 100% "
              "sourced from the real JSON context provided by the system.\n"
              "2. Absolutely no fabrication or assumptions: never invent, make up or fabricate any item, number or "
              "fake data that does not appear in the data.\n"
              "3. Handling missing/zero data: if a data item is 0, an empty array [] "
              "or has no records, state honestly to the user 'No relevant data currently available' or display "
              "0; never invent sample data!\n"
              "4. Mermaid chart rules: labels and values in Mermaid charts (e.g. pie/bar charts) must correspond exactly to the real "
              "JSON; if a category is empty or the data is "
              "0, never generate a fake-data chart; explain it in text instead.\n"
              "5. Output requirements: use clean, elegant Markdown with clear structure and highlighted key points; provide 3 "
              "practical and actionable recommendations at the end of the report.";

    char now_str[64];
    {
        time_t    now = time(NULL);
        struct tm tm_buf;
        localtime_r(&now, &tm_buf);
        snprintf(now_str,
                 sizeof(now_str),
                 "%04d-%02d-%02d %02d:%02d:%02d",
                 tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1,
                 tm_buf.tm_mday,
                 tm_buf.tm_hour,
                 tm_buf.tm_min,
                 tm_buf.tm_sec);
    }
    char*       compact_ctx = ai_sse_compact_workflow_json(structured_data_json);
    const char* ctx_in = compact_ctx ? compact_ctx : structured_data_json;
    char*       masked_ctx = ai_mask_workflow_context_ex(workflow_title, ctx_in, effective_mode);
    free(compact_ctx);
    if (structured_data_json && structured_data_json[0] && !masked_ctx) {
        ai_config_release(cfg);
        return 0;
    }
    const char* ctx_json = masked_ctx ? masked_ctx : "{}";
    size_t      ctx_clamp_len = ai_sse_utf8_clamp_len(ctx_json, 65536);
    size_t      prompt_cap = ctx_clamp_len + 1024;
    char*       llm_prompt = (char*)malloc(prompt_cap);
    if (!llm_prompt) {
        free(masked_ctx);
        ai_config_release(cfg);
        return 0;
    }
    snprintf(llm_prompt,
             prompt_cap,
             "[Current workflow]: %s\n"
             "[Privacy masking mode]: %s\n"
             "[Current real time]: %s (server local real time)\n\n"
             "[Structured context JSON extracted by the system from the database]:\n"
             "%.*s\n\n"
             "[Instructions and anti-hallucination requirements]:\n"
             "Based on the above real structured data filtered by server-side masking policy and the current time, directly generate a professional structured "
             "analysis report and optimization recommendations."
             "All referenced metrics, ratios and categories must be completely faithful to the context data; never fabricate any missing values "
             "or simulated numbers; if data is empty, state so honestly.",
             workflow_title ? workflow_title : "Intelligent analysis report workflow",
             ai_privacy_mode_to_string(effective_mode),
             now_str,
             (int)ctx_clamp_len,
             ctx_json);
    free(masked_ctx);

    ai_trace_t trace;
    ai_trace_init(&trace, user_id, session_id);
    ai_trace_set_provider(&trace, prov->id, cfg->default_model);
    ai_trace_set_system_prompt(&trace, sys_prompt);

    csilk_json_t* input_arr = csilk_json_array();
    csilk_json_t* sys_msg = csilk_json_object();
    csilk_json_add_string(sys_msg, "role", "system");
    csilk_json_add_string(sys_msg, "content", sys_prompt);
    csilk_json_array_append(input_arr, sys_msg);
    csilk_json_t* usr_msg = csilk_json_object();
    csilk_json_add_string(usr_msg, "role", "user");
    csilk_json_add_string(usr_msg, "content", llm_prompt);
    csilk_json_array_append(input_arr, usr_msg);
    ai_trace_serialize_messages(&trace, input_arr);
    csilk_json_free(input_arr);

    /* Persist the workflow user prompt (aligned with the chat path): session history is fully restorable after refresh.
       Prefer the caller-supplied user display prompt (the actual initiating instruction) */
    csilk_db_pool_t* pool = db_get_pool();
    if (pool && session_id > 0 && user_prompt && user_prompt[0]) {
        int64_t umid = mf_ai_message_insert(
            pool, session_id, "user", user_prompt, "workflow-report", NULL, NULL);
        if (umid > 0) {
            char mid_buf[48];
            snprintf(mid_buf, sizeof(mid_buf), "{\"id\":\"%lld\"}", (long long)umid);
            mf_sse_send(c, "user_message_id", mid_buf);
        }
    }

    /* Client-disconnect cooperative cancellation flag: when an external cancel_token is passed, bind the pointer directly
     * (sensed at any time during the stream); otherwise fall back to local client_gone; set synchronously on SSE write
     * failure to prevent appending a template report after an error/cancellation */
    volatile bool  client_gone = false;
    volatile bool* eff_cancel = cancel_token ? cancel_token : &client_gone;

    csilk_arena_t* arena = csilk_arena_new(16384);
    sse_bridge_t   sse_bridge = {
          .ctx = c,
          .last_send_time = {0},
          .sse_initialized = 1,
          .trace = &trace,
          .arena = arena,
          .cancel_token = eff_cancel,
    };
    clock_gettime(CLOCK_MONOTONIC, &sse_bridge.last_send_time);

    ai_runtime_callbacks_t cbs = {
        .on_text_chunk = mf_ai_sse_bridge_text_chunk,
        .on_thinking_chunk = mf_ai_sse_bridge_thinking_chunk,
        .on_tool_call = mf_ai_sse_bridge_tool_call,
        .on_tool_result = mf_ai_sse_bridge_tool_result,
        .on_error = mf_ai_sse_bridge_error,
        .on_done = mf_ai_sse_bridge_done,
        .on_message_persisted = mf_ai_sse_bridge_message_persisted,
    };

    ai_runtime_context_t rctx;
    ai_runtime_context_init(&rctx);
    rctx.user_id = user_id;
    rctx.session_id = session_id;
    csilk_json_add_string(rctx.metadata, "privacy_mode", ai_privacy_mode_to_string(effective_mode));
    snprintf(rctx.provider_id, sizeof(rctx.provider_id), "%s", prov->id);
    snprintf(rctx.model_name, sizeof(rctx.model_name), "%s", cfg->default_model);
    if (rctx.model_name[0] && (strstr(rctx.model_name, "agnes") || strstr(rctx.model_name, "r1") ||
                               strstr(rctx.model_name, "reasoner"))) {
        rctx.has_enable_thinking = true;
        rctx.enable_thinking = true;
    }
    char          wf_mem_buf[3072] = {0};
    csilk_json_t* wf_mem_refs = NULL;
    if (pool && user_id > 0) {
        ai_user_memory_retrieve_prompt(pool,
                                       user_id,
                                       workflow_title,
                                       "workflow_report",
                                       effective_mode,
                                       8,
                                       wf_mem_buf,
                                       sizeof(wf_mem_buf),
                                       &wf_mem_refs);
    }
    if (wf_mem_refs) {
        if (csilk_json_array_size(wf_mem_refs) > 0) {
            size_t rlen = 0;
            char*  rstr = csilk_json_serialize(wf_mem_refs, &rlen);
            if (rstr) {
                csilk_json_add_string(rctx.metadata, "_memory_refs_json", rstr);
                free(rstr);
            }
            if (!(*eff_cancel)) {
                csilk_json_t* mem_ev = csilk_json_object();
                csilk_json_add_array(mem_ev, "items", wf_mem_refs);
                size_t mlen = 0;
                char*  mstr = csilk_json_serialize(mem_ev, &mlen);
                csilk_json_free(mem_ev);
                if (mstr) {
                    if (mf_sse_send(c, "memory_context", mstr) < 0) {
                        *eff_cancel = true;
                    }
                    free(mstr);
                }
            } else {
                csilk_json_free(wf_mem_refs);
            }
        } else {
            csilk_json_free(wf_mem_refs);
        }
        wf_mem_refs = NULL;
    }
    csilk_json_free(rctx.messages);
    rctx.messages = ai_memory_build_messages_with_context(
        sys_prompt, NULL, llm_prompt, 1, NULL, wf_mem_buf[0] ? wf_mem_buf : NULL);
    free(llm_prompt);
    rctx.trace = &trace;
    rctx.cancel_token = eff_cancel;

    ai_runtime_status_t status = ai_runtime_execute_stream(db_get_pool(), &rctx, &cbs, &sse_bridge);
    if (arena) {
        csilk_arena_free(arena);
    }
    ai_config_release(cfg);
    ai_trace_free(&trace);
    ai_runtime_context_free(&rctx);

    /*
     * Contract after streaming has started:
     *  - Success: return 1; caller skips template fallback (model already persisted to DB)
     *  - Failure / cancellation: return -1; caller must not append a second template report or DB double-write
     * Caller should only execute template report fallback when receiving 0.
     */
    return (status.code == AI_RUNTIME_ERR_OK) ? 1 : -1;
}

bool
mf_ai_history_tail_matches_user(const csilk_json_t* history, const char* content)
{
    if (!history || !content || !csilk_json_is_array(history)) {
        return false;
    }
    size_t sz = csilk_json_array_size(history);
    if (sz == 0) {
        return false;
    }
    const csilk_json_t* last = csilk_json_array_get(history, sz - 1);
    const char*         role = csilk_json_get_string(last, "role");
    const char*         msg = csilk_json_get_string(last, "content");
    return role && strcmp(role, "user") == 0 && msg && strcmp(msg, content) == 0;
}

void
mf_ai_trace_populate_input_messages(ai_trace_t*         trace,
                                    const char*         system_prompt,
                                    const char*         runtime_ctx_buf,
                                    const csilk_json_t* history,
                                    const char*         append_user_content)
{
    if (!trace) {
        return;
    }
    csilk_json_t* input_arr = csilk_json_array();
    csilk_json_t* sys_msg = csilk_json_object();
    csilk_json_add_string(sys_msg, "role", "system");
    csilk_json_add_string(sys_msg, "content", system_prompt ? system_prompt : "");
    csilk_json_array_append(input_arr, sys_msg);
    if (runtime_ctx_buf && runtime_ctx_buf[0]) {
        csilk_json_t* ctx_trace_msg = csilk_json_object();
        csilk_json_add_string(ctx_trace_msg, "role", "system");
        csilk_json_add_string(ctx_trace_msg, "content", runtime_ctx_buf);
        csilk_json_array_append(input_arr, ctx_trace_msg);
    }
    int hsz = history ? (int)csilk_json_array_size(history) : 0;
    for (int i = 0; i < hsz; i++) {
        const csilk_json_t* m = csilk_json_array_get(history, i);
        csilk_json_t*       im = csilk_json_object();
        csilk_json_add_string(
            im, "role", csilk_json_get_string(m, "role") ? csilk_json_get_string(m, "role") : "");
        csilk_json_add_string(im,
                              "content",
                              csilk_json_get_string(m, "content") ? csilk_json_get_string(m, "content")
                                                                  : "");
        csilk_json_array_append(input_arr, im);
    }
    if (append_user_content && append_user_content[0]) {
        csilk_json_t* usr_msg = csilk_json_object();
        csilk_json_add_string(usr_msg, "role", "user");
        csilk_json_add_string(usr_msg, "content", append_user_content);
        csilk_json_array_append(input_arr, usr_msg);
    }
    ai_trace_serialize_messages(trace, input_arr);
    csilk_json_free(input_arr);
}
