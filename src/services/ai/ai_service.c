#include "services/ai/ai_service_priv.h"
#include "common/sse_async.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/memory/memory_distill.h"
#include "services/ai/memory/memory_sync.h"
#include "services/ai/coding/lsp/coding_lsp.h"
#include "services/ai/runner/runner_broker.h"

void
ai_service_priv_utf8_truncate(char* str, size_t max_chars, size_t max_bytes)
{
    if (!str || !*str) {
        return;
    }
    size_t char_count = 0;
    size_t byte_idx = 0;
    size_t valid_byte_len = 0;

    while (str[byte_idx] != '\0') {
        unsigned char c = (unsigned char)str[byte_idx];
        size_t        char_len = 1;
        if ((c & 0x80) == 0) {
            char_len = 1;
        } else if ((c & 0xE0) == 0xC0) {
            char_len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            char_len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            char_len = 4;
        } else {
            char_len = 1;
        }

        /* Check if full character sequence exists in buffer */
        int complete = 1;
        for (size_t i = 1; i < char_len; i++) {
            if (str[byte_idx + i] == '\0' || ((unsigned char)str[byte_idx + i] & 0xC0) != 0x80) {
                complete = 0;
                break;
            }
        }
        if (!complete) {
            break;
        }

        if (char_count >= max_chars || (byte_idx + char_len) > max_bytes) {
            break;
        }

        byte_idx += char_len;
        valid_byte_len = byte_idx;
        char_count++;
    }

    str[valid_byte_len] = '\0';
}

void
ai_init(csilk_db_pool_t* pool)
{
    ai_config_provider_init(pool);
    ai_summary_pool_init();
    ai_memory_sync_init();
    ai_memory_distill_pool_init();
    ai_memory_sync_kick(pool);
}

void
ai_shutdown(void)
{
    coding_compact_precompute_cancel();
    ai_memory_distill_pool_shutdown();
    ai_memory_sync_shutdown();
    ai_summary_pool_shutdown();
    /* Shut down the MCP stdio child process pool first (SIGTERM->SIGKILL) to avoid leaving orphan processes */
    int killed = mf_mcp_stdio_pool_shutdown();
    if (killed > 0) {
        CSILK_LOG_I("ai_shutdown: terminated %d idle MCP stdio children", killed);
    }
    int lsp_killed = coding_lsp_pool_shutdown();
    if (lsp_killed > 0) {
        CSILK_LOG_I("ai_shutdown: terminated %d idle LSP children", lsp_killed);
    }
    ai_config_provider_shutdown();
}

void
ai_chat_handler(csilk_ctx_t* c)
{
    int64_t user_id = ctx_user_id(c);
    if (user_id < 0) {
        return;
    }

    csilk_json_t* body = mf_bind_json(c);
    if (!body) {
        respond_bad_request(c, "Request body must be JSON");
        return;
    }

    int64_t     session_id = db_get_int(body, "session_id");
    const char* content = csilk_json_get_string(body, "content");
    const char* model_override = csilk_json_get_string(body, "model");
    const char* provider_override = csilk_json_get_string(body, "provider");
    const char* runner_id_req = csilk_json_get_string(body, "runner_id");
    if (runner_id_req && runner_id_req[0]) {
        if (runner_broker_get(user_id, runner_id_req, NULL) != 0) {
            csilk_json_free(body);
            respond_error(c, 404, "The specified local Runner does not exist or is offline");
            return;
        }
    }
    int         regenerate = csilk_json_get_bool(body, "regenerate");
    /* Edit & resend: truncate history from this message (inclusive) before storing new content; default 0 means no truncation */
    int64_t truncate_from_id = db_get_int(body, "truncate_from_id");
    double  req_temperature = db_get_num(body, "temperature");
    bool    has_req_temperature = (csilk_json_get(body, "temperature") != NULL);
    int     req_max_tokens = (int)db_get_int(body, "max_tokens");
    double  req_top_p = db_get_num(body, "top_p");

    csilk_json_t* et_node = csilk_json_get(body, "enable_thinking");
    bool          has_enable_thinking = false;
    bool          enable_thinking = false;
    if (et_node) {
        has_enable_thinking = true;
        enable_thinking = csilk_json_as_bool(et_node, false);
    }

    const char* image_urls[AI_VISION_MAX_IMAGES] = {0};
    int         image_count = 0;
    csilk_json_t* images_node = csilk_json_get(body, "images");
    if (images_node) {
        if (!csilk_json_is_array(images_node)) {
            csilk_json_free(body);
            respond_bad_request(c, "images must be an array of image data URLs");
            return;
        }
        size_t img_n = csilk_json_array_size(images_node);
        if (img_n > AI_VISION_MAX_IMAGES) {
            csilk_json_free(body);
            respond_bad_request(c, "At most 3 images may be attached per conversation turn");
            return;
        }
        for (size_t i = 0; i < img_n; i++) {
            const csilk_json_t* item = csilk_json_array_get(images_node, i);
            const char*         u = NULL;
            if (csilk_json_is_string(item)) {
                u = csilk_json_string_value(item);
            } else if (csilk_json_is_object(item)) {
                u = csilk_json_get_string(item, "url");
            }
            ai_vision_image_t tmp_img;
            if (!u || ai_vision_parse_data_url(u, &tmp_img) != 0) {
                csilk_json_free(body);
                respond_bad_request(
                    c,
                    "Image format unsupported or exceeds size limit (only PNG/JPG/WebP/GIF data URLs, max 10MB each)");
                return;
            }
            image_urls[image_count++] = u;
        }
    }

    static const char kDefaultImagePrompt[] =
        "Please analyze the content of this image and provide a description.";
    const char* effective_content = (content && content[0]) ? content : NULL;
    if (!effective_content && image_count > 0) {
        effective_content = kDefaultImagePrompt;
    }

    /* Acquire an AI config snapshot reference (held for the whole handler so hot reload cannot leave prov/cfg pointers dangling) */
    ai_config_t* cfg = ai_config_acquire();

    if (!effective_content) {
        csilk_json_free(body);
        respond_bad_request(c, "content must not be empty");
        ai_config_release(cfg);
        return;
    }

    if (!cfg || cfg->provider_count <= 0) {
        csilk_json_free(body);
        respond_error(c, 500, "AI service is not configured; please configure a provider in settings first");
        ai_config_release(cfg);
        return;
    }

    csilk_db_pool_t* pool = db_get_pool();

    const char*       req_privacy = csilk_json_get_string(body, "privacy_mode");
    ai_privacy_mode_t effective_mode =
        ai_privacy_mode_effective(ai_privacy_mode_from_env(),
                                  ai_privacy_mode_parse(cfg->privacy_mode),
                                  ai_privacy_mode_parse(req_privacy));

    ai_provider_t* prov = NULL;
    char           provider_buf[64] = {0};
    char           model_buf[128] = {0};
    if (provider_override && provider_override[0]) {
        strncpy(provider_buf, provider_override, sizeof(provider_buf) - 1);
        prov = ai_config_find_provider(cfg, provider_buf);
    }
    if (!prov) {
        prov = ai_config_default_provider(cfg);
    }
    if (!prov) {
        csilk_json_free(body);
        respond_error(c, 500, "No available AI provider found");
        ai_config_release(cfg);
        return;
    }
    char key_chk[512] = {0};
    bool has_key = (ai_provider_resolve_api_key(prov, key_chk, sizeof(key_chk)) == 0);
    explicit_bzero(key_chk, sizeof(key_chk));
    if (!has_key && strcmp(ai_provider_resolve_driver(prov), "ollama") != 0) {
        csilk_json_free(body);
        respond_error(c, 500, "AI service is not configured; please configure a provider in settings first");
        ai_config_release(cfg);
        return;
    }
    /* Model selection priority: explicit model_override > ai_settings.default_model > provider.models[0].
     * default_model is the model actually chosen by the user; models[0] is merely the first item of the
     * provider's model list and is often unavailable/deprecated (e.g. 01-ai/yi-large), hitting it directly causes 404. */
    const char* model_sel =
        (model_override && model_override[0])
            ? model_override
            : (cfg->default_model[0] ? cfg->default_model
                                     : ((prov->models && prov->model_count > 0 &&
                                         prov->models[0] && prov->models[0][0])
                                            ? prov->models[0]
                                            : "default"));
    if (!model_sel) {
        model_sel = "default";
    }
    snprintf(model_buf, sizeof(model_buf), "%s", model_sel);

    /* session: create if new, or auto-title the default "New chat" session */
    int64_t sid = session_id;
    if (sid <= 0) {
        char title[256];
        strncpy(title, effective_content, sizeof(title) - 1);
        title[sizeof(title) - 1] = '\0';
        ai_service_priv_utf8_truncate(title, 20, 60);
        if (title[0] == '\0') {
            snprintf(title, sizeof(title), "New chat");
        }
        sid = mf_ai_session_insert(pool, user_id, title, model_buf, prov->id);
        if (sid <= 0) {
            csilk_json_free(body);
            respond_error(c, 500, "Failed to create session");
            ai_config_release(cfg);
            return;
        }
    } else {
        csilk_json_t* sess = mf_ai_session_get(pool, user_id, sid);
        if (!sess) {
            csilk_json_free(body);
            respond_not_found(c);
            ai_config_release(cfg);
            return;
        }
        const char* current_title = csilk_json_get_string(csilk_json_array_get(sess, 0), "title");
        if (current_title && strcmp(current_title, "New chat") == 0 && !regenerate) {
            char title[256];
            strncpy(title, effective_content, sizeof(title) - 1);
            title[sizeof(title) - 1] = '\0';
            ai_service_priv_utf8_truncate(title, 20, 60);
            if (title[0] != '\0') {
                mf_ai_session_update(pool, user_id, sid, title, NULL, NULL);
            }
        }
        csilk_json_free(sess);
        if (regenerate) {
            mf_ai_message_delete_last_assistant(pool, sid);
        }
        /* Edit & resend: first truncate all history from the edited message (inclusive), then store new content.
           Must run before loading history, otherwise context would include the old tail about to be deleted */
        if (!regenerate && truncate_from_id > 0) {
            mf_ai_messages_delete_from(pool, sid, truncate_from_id);
        }
    }

    /* persist user message (skip on regenerate — already in history; never persist raw base64 images) */
    int64_t user_msg_id = 0;
    if (!regenerate) {
        user_msg_id =
            mf_ai_message_insert(pool, sid, "user", effective_content, model_buf, NULL, NULL);
    }

    ai_chat_async_job_t* job = (ai_chat_async_job_t*)calloc(1, sizeof(*job));
    if (!job) {
        csilk_json_free(body);
        ai_config_release(cfg);
        respond_error(c, 500, "Failed to allocate async session task");
        return;
    }
    job->body = body;
    job->cfg = cfg;
    job->pool = pool;
    job->user_id = user_id;
    job->sid = sid;
    job->user_msg_id = user_msg_id;
    job->regenerate = regenerate;
    job->req_temperature = req_temperature;
    job->has_req_temperature = has_req_temperature;
    job->req_max_tokens = req_max_tokens;
    job->req_top_p = req_top_p;
    job->has_enable_thinking = has_enable_thinking;
    job->enable_thinking = enable_thinking;
    job->effective_mode = effective_mode;
    snprintf(job->provider_id, sizeof(job->provider_id), "%s", prov->id);
    snprintf(job->model_buf, sizeof(job->model_buf), "%s", model_buf);
    job->image_count = image_count;
    for (int i = 0; i < image_count; i++) {
        job->image_urls[i] = image_urls[i];
    }
    job->effective_content = effective_content;
    if (runner_id_req && runner_id_req[0]) {
        snprintf(job->runner_id, sizeof(job->runner_id), "%s", runner_id_req);
    }

    /* SSE init must run on the owning I/O event loop thread to lock chunked response headers and encryption context */
    mf_sse_init(c);

    int sub_rc = mf_sse_async_submit(
        c, ai_service_priv_chat_async_run, job, ai_service_priv_chat_async_cleanup);
    if (sub_rc == 0) {
        return;
    }
    if (sub_rc == 1) {
        ai_service_priv_chat_async_run(c, job);
        ai_service_priv_chat_async_cleanup(job);
        return;
    }
    mf_sse_end(c);
    ai_service_priv_chat_async_cleanup(job);
}
