#include "cli/config/coding_config.h"
#include "services/ai/model/cmodel_chat.h"
#include "csilk/core/json/json.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_text(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(content);
    assert(fwrite(content, 1, len, fp) == len);
    assert(fclose(fp) == 0);
}

int
main(void)
{
    /* 1. Empty request/ext returns NULL */
    {
        csilk_ai_chat_request_t req = {0};
        ai_cmodel_chat_ext_t    ext = {0};
        char* opts = ai_cmodel_build_provider_options_json("openai_responses", &req, &ext);
        assert(opts == NULL);
    }

    /* 2. OpenAI Responses: fast -> priority, verbosity -> text.verbosity, xhigh + concise */
    {
        csilk_ai_chat_request_t req = {
            .reasoning_effort = "xhigh",
        };
        ai_cmodel_chat_ext_t ext = {
            .service_tier = "fast",
            .text_verbosity = "low",
            .reasoning_summary = "concise",
        };
        char* opts = ai_cmodel_build_provider_options_json("openai_responses", &req, &ext);
        assert(opts != NULL);
        csilk_json_t* root = csilk_json_parse(opts);
        free(opts);
        assert(root != NULL);
        const csilk_json_t* ns = csilk_json_get_object(root, "openai_responses");
        assert(ns != NULL);
        assert(strcmp(csilk_json_get_string(ns, "service_tier"), "priority") == 0);
        const csilk_json_t* text_obj = csilk_json_get_object(ns, "text");
        assert(text_obj != NULL);
        assert(strcmp(csilk_json_get_string(text_obj, "verbosity"), "low") == 0);
        const csilk_json_t* r_obj = csilk_json_get_object(ns, "reasoning");
        assert(r_obj != NULL);
        assert(strcmp(csilk_json_get_string(r_obj, "effort"), "xhigh") == 0);
        assert(strcmp(csilk_json_get_string(r_obj, "summary"), "concise") == 0);
        csilk_json_free(root);
    }

    /* 3. OpenAI Responses: minimal + summary="none" omits summary, flex stays flex */
    {
        csilk_ai_chat_request_t req = {
            .reasoning_effort = "minimal",
        };
        ai_cmodel_chat_ext_t ext = {
            .service_tier = "flex",
            .reasoning_summary = "none",
        };
        char* opts = ai_cmodel_build_provider_options_json("openai_responses", &req, &ext);
        assert(opts != NULL);
        csilk_json_t* root = csilk_json_parse(opts);
        free(opts);
        assert(root != NULL);
        const csilk_json_t* ns = csilk_json_get_object(root, "openai_responses");
        assert(ns != NULL);
        assert(strcmp(csilk_json_get_string(ns, "service_tier"), "flex") == 0);
        const csilk_json_t* r_obj = csilk_json_get_object(ns, "reasoning");
        assert(r_obj != NULL);
        assert(strcmp(csilk_json_get_string(r_obj, "effort"), "minimal") == 0);
        assert(csilk_json_get(r_obj, "summary") == NULL);
        csilk_json_free(root);
    }

    /* 4. OpenAI Chat Completions: fast -> priority, text.verbosity NOT emitted */
    {
        csilk_ai_chat_request_t req = {
            .reasoning_effort = "high",
        };
        ai_cmodel_chat_ext_t ext = {
            .service_tier = "fast",
            .text_verbosity = "high",
            .reasoning_summary = "detailed",
        };
        char* opts = ai_cmodel_build_provider_options_json("openai", &req, &ext);
        assert(opts != NULL);
        csilk_json_t* root = csilk_json_parse(opts);
        free(opts);
        assert(root != NULL);
        const csilk_json_t* ns = csilk_json_get_object(root, "openai");
        assert(ns != NULL);
        assert(strcmp(csilk_json_get_string(ns, "service_tier"), "priority") == 0);
        assert(csilk_json_get(ns, "text") == NULL);
        assert(strcmp(csilk_json_get_string(ns, "reasoning_effort"), "high") == 0);
        csilk_json_free(root);
    }

    /* 5. Config TOML parsing, overrides, strict validation, origin tracking */
    {
        char tmpl[] = "/tmp/pico-wire-test-XXXXXX";
        char* root = mkdtemp(tmpl);
        assert(root != NULL);
        char home[512], ws[512], toml_p[544];
        snprintf(home, sizeof(home), "%s/home", root);
        snprintf(ws, sizeof(ws), "%s/ws", root);
        snprintf(toml_p, sizeof(toml_p), "%s/config.toml", home);
        assert(mkdir(home, 0700) == 0);
        assert(mkdir(ws, 0700) == 0);

        setenv("PICO_AGENT_HOME", home, 1);
        unsetenv("PICO_AGENT_REQUIREMENTS_FILE");
        unsetenv("CODEX_REQUIREMENTS_FILE");
        write_text(toml_p,
                   "model_reasoning_effort = \"xhigh\"\n"
                   "service_tier = \"fast\"\n"
                   "model_reasoning_summary = \"detailed\"\n"
                   "model_verbosity = \"low\"\n");

        pico_coding_config_t cfg;
        pico_coding_config_load_opts_t lopts = {.strict = true};
        char err[256] = {0};
        assert(pico_coding_config_load_ex(ws, NULL, &lopts, &cfg, err, sizeof(err)) == 0);
        assert(strcmp(cfg.reasoning_effort, "xhigh") == 0);
        assert(strcmp(cfg.service_tier, "fast") == 0);
        assert(cfg.origin_service_tier == PICO_CFG_ORIGIN_USER);
        assert(strcmp(cfg.model_reasoning_summary, "detailed") == 0);
        assert(strcmp(cfg.model_verbosity, "low") == 0);

        assert(pico_coding_config_apply_override(&cfg, "reasoning_effort=minimal") == 0);
        assert(strcmp(cfg.reasoning_effort, "minimal") == 0);
        assert(pico_coding_config_apply_override(&cfg, "service_tier=flex") == 0);
        assert(strcmp(cfg.service_tier, "flex") == 0);
        assert(cfg.origin_service_tier == PICO_CFG_ORIGIN_CLI);
        assert(pico_coding_config_apply_override(&cfg, "fast_mode=true") == 0);
        assert(strcmp(cfg.service_tier, "fast") == 0);
        assert(pico_coding_config_apply_override(&cfg, "model_reasoning_summary=none") == 0);
        assert(strcmp(cfg.model_reasoning_summary, "none") == 0);
        assert(pico_coding_config_apply_override(&cfg, "service_tier=bogus") != 0);

        unlink(toml_p);
        rmdir(ws);
        rmdir(home);
        rmdir(root);
    }

    printf("ALL test_codex_model_wire assertions PASSED.\n");
    return 0;
}
