#include "services/ai/memory/memory_merge.h"
#include "services/ai/memory/memory_merge_internal.h"
#include "application/ai/config_provider.h"
#include "common/ai_config.h"
#include "common/http_safety.h"
#include "services/ai/memory/embedding_client.h"
#include "services/ai/memory/memory_distill_internal.h"
#include "services/ai/memory/memory_ranker.h"
#include "services/ai/memory/user_memory.h"
#include "services/ai/model/provider.h"
#include "services/ai/tools/mask.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mf_memory_merge_llm_test_fn_t s_llm_test_fn = NULL;
static void*                         s_llm_test_ud = NULL;

void
mf_memory_merge_set_llm_test_fn(mf_memory_merge_llm_test_fn_t fn, void* user_data)
{
    s_llm_test_fn = fn;
    s_llm_test_ud = user_data;
}

bool
mf_memory_merge_cluster_is_rule_only(const merge_item_t* items,
                                     const int*          members,
                                     int                 mcnt,
                                     int                 primary_idx)
{
    if (items[primary_idx].is_user) {
        return true;
    }
    const char* pc = items[primary_idx].content;
    for (int i = 0; i < mcnt; i++) {
        int idx = members[i];
        if (idx == primary_idx) {
            continue;
        }
        const char* sc = items[idx].content;
        bool        contained = (strstr(pc, sc) != NULL);
        if (!contained &&
            ai_memory_lexical_overlap(items[primary_idx].embed_text, items[idx].embed_text) <
                MERGE_LEX_RULE_ONLY_THRESHOLD) {
            return false;
        }
    }
    return true;
}

static bool
resolve_llm_for_merge(char*  dname,
                      size_t dname_sz,
                      char*  api_key,
                      size_t key_sz,
                      char*  base_url,
                      size_t url_sz,
                      char*  model,
                      size_t model_sz)
{
    ai_config_t*      cfg = ai_config_acquire();
    ai_provider_t*    prov = cfg ? ai_config_default_provider(cfg) : NULL;
    ai_privacy_mode_t pm =
        ai_privacy_mode_effective(ai_privacy_mode_from_env(),
                                  ai_privacy_mode_parse(cfg ? cfg->privacy_mode : NULL),
                                  AI_PRIVACY_FULL);
    if (!prov) {
        if (cfg) {
            ai_config_release(cfg);
        }
        return false;
    }
    const char* resolved_drv = ai_provider_resolve_driver(prov);
    bool        is_ollama = (strcmp(resolved_drv, "ollama") == 0);
    bool        is_local_ollama =
        is_ollama && (!prov->base_url[0] || ai_embedding_is_local_endpoint(prov->base_url, NULL));
    if (pm != AI_PRIVACY_FULL && !is_local_ollama) {
        ai_config_release(cfg);
        return false;
    }
    bool has_key = (ai_provider_resolve_api_key(prov, api_key, key_sz) == 0);
    bool url_ok =
        !prov->base_url[0] ||
        (mf_http_validate_and_resolve_url(prov->base_url,
                                          512,
                                          ai_provider_allow_local(resolved_drv),
                                          mf_http_env_has_proxy(),
                                          NULL,
                                          0) == 0);
    if ((!has_key && !is_ollama) || !url_ok) {
        explicit_bzero(api_key, key_sz);
        ai_config_release(cfg);
        return false;
    }
    snprintf(dname, dname_sz, "%s", resolved_drv);
    snprintf(base_url, url_sz, "%s", prov->base_url[0] ? prov->base_url : "");
    snprintf(model,
             model_sz,
             "%s",
             cfg->default_model[0]
                 ? cfg->default_model
                 : ((prov->models && prov->model_count > 0 && prov->models[0]) ? prov->models[0]
                                                                               : "gpt-4o-mini"));
    ai_config_release(cfg);
    return true;
}

bool
mf_memory_merge_can_use_llm(void)
{
    char dk[16] = {0}, ak[512] = {0}, bu[512] = {0}, md[128] = {0};
    bool ok = resolve_llm_for_merge(
        dk, sizeof(dk), ak, sizeof(ak), bu, sizeof(bu), md, sizeof(md));
    explicit_bzero(ak, sizeof(ak));
    return ok;
}

static bool
parse_merged_json(const char* raw, char* out_title, size_t t_sz, char* out_content, size_t c_sz)
{
    if (!raw || !raw[0]) {
        return false;
    }
    const char* lb = strchr(raw, '{');
    const char* rb = strrchr(raw, '}');
    if (!lb || !rb || rb <= lb) {
        return false;
    }
    size_t len = (size_t)(rb - lb + 1);
    if (len > 4096) {
        return false;
    }
    char* slice = (char*)malloc(len + 1);
    if (!slice) {
        return false;
    }
    memcpy(slice, lb, len);
    slice[len] = '\0';
    csilk_json_t* obj = csilk_json_parse(slice);
    free(slice);
    if (!obj || !csilk_json_is_object(obj)) {
        if (obj) {
            csilk_json_free(obj);
        }
        return false;
    }
    const char* t = csilk_json_get_string(obj, "title");
    const char* c = csilk_json_get_string(obj, "content");
    if (!c || !c[0]) {
        csilk_json_free(obj);
        return false;
    }
    char clean_t[200], clean_c[960];
    ai_user_memory_sanitize_text(t ? t : "", clean_t, sizeof(clean_t));
    ai_user_memory_sanitize_text(c, clean_c, sizeof(clean_c));
    csilk_json_free(obj);
    if (!clean_c[0]) {
        return false;
    }
    mf_memory_distill_utf8_copy_safe(out_title, t_sz, clean_t, t_sz - 1);
    mf_memory_distill_utf8_copy_safe(out_content, c_sz, clean_c, c_sz - 1);
    return out_content[0] != '\0';
}

bool
mf_memory_merge_try_llm_synthesize(const merge_item_t* items,
                                   const int*          members,
                                   int                 mcnt,
                                   char*               out_title,
                                   size_t              t_sz,
                                   char*               out_content,
                                   size_t              c_sz)
{
    char dname[16] = {0}, api_key[512] = {0}, base_url[512] = {0}, model[128] = {0};
    if (!resolve_llm_for_merge(dname,
                               sizeof(dname),
                               api_key,
                               sizeof(api_key),
                               base_url,
                               sizeof(base_url),
                               model,
                               sizeof(model))) {
        return false;
    }
    size_t need = 128;
    for (int i = 0; i < mcnt; i++) {
        const merge_item_t* it = &items[members[i]];
        need += strlen(it->title) + strlen(it->content) + 48;
    }
    if (need > 262144) {
        explicit_bzero(api_key, sizeof(api_key));
        return false;
    }
    char* prompt = (char*)malloc(need);
    if (!prompt) {
        explicit_bzero(api_key, sizeof(api_key));
        return false;
    }
    int w = snprintf(prompt, need, "Please merge the following long-term memories on the same topic into one concise memory:\n");
    if (w < 0 || (size_t)w >= need) {
        free(prompt);
        explicit_bzero(api_key, sizeof(api_key));
        return false;
    }
    size_t off = (size_t)w;
    for (int i = 0; i < mcnt; i++) {
        const merge_item_t* it = &items[members[i]];
        w = snprintf(prompt + off,
                     need - off,
                     "%d. Title: %s | Content: %s\n",
                     i + 1,
                     it->title,
                     it->content);
        if (w < 0 || (size_t)w >= (need - off)) {
            free(prompt);
            explicit_bzero(api_key, sizeof(api_key));
            return false;
        }
        off += (size_t)w;
    }
    ai_mask_pii_text(prompt, prompt, off + 1);

    if (s_llm_test_fn) {
        char mock_resp[4096] = {0};
        int  trc = s_llm_test_fn(prompt, mock_resp, sizeof(mock_resp), s_llm_test_ud);
        free(prompt);
        explicit_bzero(api_key, sizeof(api_key));
        return (trc == 0 && mock_resp[0] &&
                parse_merged_json(mock_resp, out_title, t_sz, out_content, c_sz));
    }

    csilk_ai_t* inst = csilk_ai_new(dname, api_key, base_url[0] ? base_url : NULL);
    explicit_bzero(api_key, sizeof(api_key));
    if (!inst) {
        free(prompt);
        return false;
    }
    csilk_ai_message_t msgs[2] = {
        {.role = "system",
         .content = "You are a long-term memory organizer. Please fuse several similar memories into one, preserving all key facts, ru"
                    "les and entities,"
                    "and removing duplicate phrasing. Output only a pure JSON "
                    "object: {\"title\":\"<=30 char title\",\"content\":\"<=200 char body\"}."},
        {.role = "user",   .content = prompt                                                  },
    };
    csilk_ai_chat_request_t req = {
        .model = model,
        .messages = msgs,
        .message_count = 2,
        .temperature = 0.1,
        .max_tokens = 512,
        .stream = 0,
        .timeout_ms = 30000,
    };
    csilk_ai_chat_response_t res = {0};
    bool ok = (csilk_ai_chat(inst, &req, &res) == 0 && res.content && res.content[0] &&
               parse_merged_json(res.content, out_title, t_sz, out_content, c_sz));
    csilk_ai_chat_response_free(&res);
    csilk_ai_free(inst);
    free(prompt);
    return ok;
}
