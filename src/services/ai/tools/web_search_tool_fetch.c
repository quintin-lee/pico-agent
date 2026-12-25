#include "services/ai/tools/web_search_internal.h"
#include "services/ai/tools/web_search_tool_priv.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/web_search_tool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* -------------------------------------------------------------------------- */
/* Tool execution entry: fetch_webpage                                                 */
/* -------------------------------------------------------------------------- */

static bool
url_prefers_direct_fetch(const char* url)
{
    if (!url || !url[0]) {
        return false;
    }
    const char* host = strstr(url, "://");
    host = host ? (host + 3) : url;
    if (strncasecmp(host, "raw.githubusercontent.com/", 26) == 0 ||
        strncasecmp(host, "api.github.com/", 15) == 0) {
        return true;
    }
    const char* path = strchr(host, '/');
    if (!path) {
        return false;
    }
    const char* end = path;
    while (*end && *end != '?' && *end != '#') {
        end++;
    }
    size_t plen = (size_t)(end - path);
    static const char* const k_exts[] = {
        ".json", ".txt", ".md", ".markdown", ".yaml", ".yml", ".toml", ".xml", ".csv",
        ".c",    ".h",   ".py", ".rs",       ".go",   ".ts",  ".js",
    };
    for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); i++) {
        size_t elen = strlen(k_exts[i]);
        if (plen >= elen && strncasecmp(end - elen, k_exts[i], elen) == 0) {
            return true;
        }
    }
    return false;
}

static bool
content_type_is_html(const char* ct)
{
    if (!ct || !ct[0]) {
        return true;
    }
    if (strcasestr(ct, "html") != NULL || strcasestr(ct, "xhtml") != NULL) {
        return true;
    }
    return false;
}

char*
web_search_tool_priv_exec_fetch_webpage(const ai_tool_t*         tool,
                                        const ai_tool_context_t* ctx,
                                        const csilk_json_t*      args)
{
    (void)tool;
    if (!args) {
        return strdup("{\"error\":\"invalid_parameters\",\"message\":\"missing url\"}");
    }

    const char* url = csilk_json_get_string(args, "url");
    if (!url || !url[0]) {
        return strdup("{\"error\":\"invalid_parameters\",\"message\":\"url must be non-empty\"}");
    }

    /* 1. SSRF block check */
    if (!mf_ai_rule_validate_url(url, 4096)) {
        return strdup("{\"error\":\"forbidden_url\",\"message\":\"Access to local or private "
                      "network addresses is prohibited for security.\"}");
    }

    size_t max_chars = 8000;
    double mc = db_get_num(args, "max_chars");
    if (mc >= 500.0 && mc <= 32000.0) {
        max_chars = (size_t)mc;
    } else if (mc > 32000.0) {
        max_chars = 32000;
    }
    bool raw = csilk_json_as_bool(csilk_json_get(args, "raw"), false);

    const volatile bool* cancel_token = ctx ? ctx->cancel_token : NULL;
    if (cancel_token && *cancel_token) {
        return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
    }

    char*       content_text = NULL;
    char        extracted_title[512];
    char        content_type[128];
    const char* source = "direct";
    bool        preserve_raw = raw;
    extracted_title[0] = '\0';
    content_type[0] = '\0';

    const char* force_direct_env = getenv("PICO_AGENT_FETCH_DIRECT");
    bool        skip_jina = raw || url_prefers_direct_fetch(url) ||
                     (force_direct_env && strcmp(force_direct_env, "1") == 0);

    /* 2. Primary channel (HTML pages only, non-raw/direct mode): extract structured Markdown via Jina Reader */
    if (!skip_jina) {
        char   jina_url[4096 + 32];
        int    jlen = snprintf(jina_url, sizeof(jina_url), "https://r.jina.ai/%s", url);
        char*  jina_body = NULL;
        size_t jina_len = 0;
        long   jina_code = 0;
        char   jina_ct[128] = {0};
        int    rc = (jlen > 0 && (size_t)jlen < sizeof(jina_url))
                        ? mf_web_curl_http_get_ex(jina_url,
                                                  DEFAULT_FETCH_TIMEOUT_MS,
                                                  "text/plain",
                                                  NULL,
                                                  &jina_body,
                                                  &jina_len,
                                                  &jina_code,
                                                  jina_ct,
                                                  sizeof(jina_ct),
                                                  cancel_token)
                        : -1;

        if (rc == -4 || (cancel_token && *cancel_token)) {
            free(jina_body);
            return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
        }
        if (rc == 0 && jina_body && jina_code == 200 && jina_len > 0) {
            source = "jina";
            if (jina_ct[0]) {
                snprintf(content_type, sizeof(content_type), "%s", jina_ct);
            }
            if (strncmp(jina_body, "Title: ", 7) == 0) {
                const char* nl = strchr(jina_body, '\n');
                if (nl) {
                    size_t tlen = (size_t)(nl - (jina_body + 7));
                    if (tlen >= sizeof(extracted_title)) {
                        tlen = sizeof(extracted_title) - 1;
                    }
                    memcpy(extracted_title, jina_body + 7, tlen);
                    extracted_title[tlen] = '\0';
                }
            }
            content_text = jina_body; /* Transfer ownership */
        } else {
            free(jina_body);
        }
    }

    /* 3. Direct / fallback channel: direct HTTP GET, distinguish plain text/JSON/Markdown vs HTML by Content-Type */
    if (!content_text) {
        char*  direct_body = NULL;
        size_t direct_len = 0;
        long   direct_code = 0;
        int    direct_rc = mf_web_curl_http_get_ex(url,
                                                DEFAULT_FETCH_TIMEOUT_MS,
                                                "text/markdown,text/plain,application/json,text/html;q=0.9,*/*;q=0.8",
                                                NULL,
                                                &direct_body,
                                                &direct_len,
                                                &direct_code,
                                                content_type,
                                                sizeof(content_type),
                                                cancel_token);

        if (direct_rc == -4 || (cancel_token && *cancel_token)) {
            free(direct_body);
            return strdup("{\"error\":\"cancelled\",\"message\":\"The user cancelled this operation\"}");
        }
        if (direct_rc == -2) {
            free(direct_body);
            return strdup("{\"error\":\"forbidden_redirect_url\",\"message\":\"Redirect to "
                          "internal subnet was blocked.\"}");
        }
        if (direct_rc != 0 || !direct_body || direct_code >= 400) {
            free(direct_body);
            const char* err_kind = (direct_rc == -3)
                                       ? "memory_error"
                                       : ((direct_rc != 0) ? "network_error" : "fetch_failed");
            csilk_json_t* err = csilk_json_object();
            csilk_json_add_string(err, "error", err_kind);
            csilk_json_add_number(err, "status_code", (double)direct_code);
            csilk_json_add_string(err, "url", url);
            size_t elen = 0;
            char*  estr = csilk_json_serialize(err, &elen);
            csilk_json_free(err);
            return estr;
        }

        source = "direct";
        if (!raw && content_type_is_html(content_type)) {
            const char* t_start = strstr(direct_body, "<title");
            if (t_start) {
                const char* inner = strchr(t_start, '>');
                if (inner) {
                    inner++;
                    const char* t_end = strstr(inner, "</title>");
                    if (t_end) {
                        size_t tlen = (size_t)(t_end - inner);
                        if (tlen >= sizeof(extracted_title)) {
                            tlen = sizeof(extracted_title) - 1;
                        }
                        memcpy(extracted_title, inner, tlen);
                        extracted_title[tlen] = '\0';
                        char* utitle = mf_web_html_unescape_entities(extracted_title);
                        strncpy(extracted_title, utitle, sizeof(extracted_title) - 1);
                        extracted_title[sizeof(extracted_title) - 1] = '\0';
                        free(utitle);
                    }
                }
            }
            content_text = mf_web_html_strip_tags(direct_body);
            free(direct_body);
        } else {
            preserve_raw = true;
            content_text = direct_body; /* Preserve JSON/Markdown/plain-text intact */
        }
    }

    if (!content_text) {
        content_text = strdup("");
    } else if (!preserve_raw) {
        char* cleaned = ai_strip_markdown_images(content_text);
        if (cleaned) {
            free(content_text);
            content_text = cleaned;
        }
    }

    /* 4. Token-budget-safe truncation (aligned to UTF-8 character boundary) */
    bool   truncated = false;
    size_t clen = strlen(content_text);
    if (clen > max_chars) {
        mf_utf8_truncate(content_text, max_chars);
        truncated = true;
        const char* banner = "\n\n[Content truncated due to character limit]";
        size_t      banner_len = strlen(banner);
        size_t      cur_len = strlen(content_text);
        char*       expanded = (char*)realloc(content_text, cur_len + banner_len + 1);
        if (expanded) {
            content_text = expanded;
            memcpy(content_text + cur_len, banner, banner_len + 1);
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_string(res, "url", url);
    csilk_json_add_string(res, "title", extracted_title);
    csilk_json_add_string(res, "source", source);
    if (content_type[0]) {
        csilk_json_add_string(res, "content_type", content_type);
    }
    csilk_json_add_string(res, "content", content_text);
    csilk_json_add_bool(res, "truncated", truncated);

    free(content_text);
    size_t out_len = 0;
    char*  serialized = csilk_json_serialize(res, &out_len);
    csilk_json_free(res);
    return serialized;
}
