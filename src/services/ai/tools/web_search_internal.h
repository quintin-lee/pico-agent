#pragma once

#include "services/ai/tools/web_search_tool.h"
#include "services/ai/tools/tool_spec.h"
#include "services/ai/runtime/loop.h"
#include "domain/ai/rules.h"
#include "common/db.h"
#include "common/http_safety.h"
#include <stdbool.h>
#include <stddef.h>

#define DEFAULT_SEARCH_TIMEOUT_MS 8000L
#define DEFAULT_FETCH_TIMEOUT_MS 10000L

int mf_web_curl_http_get_ex(const char*          initial_url,
                            long                 timeout_ms,
                            const char*          accept_header,
                            const char*          extra_header,
                            char**               out_body,
                            size_t*              out_len,
                            long*                out_http_code,
                            char*                out_content_type,
                            size_t               content_type_cap,
                            const volatile bool* cancel_token);

int mf_web_curl_http_get(const char*          initial_url,
                         long                 timeout_ms,
                         const char*          accept_header,
                         char**               out_body,
                         size_t*              out_len,
                         long*                out_http_code,
                         const volatile bool* cancel_token);

char* mf_web_html_unescape_entities(const char* src);
char* mf_web_html_strip_tags(const char* html);
