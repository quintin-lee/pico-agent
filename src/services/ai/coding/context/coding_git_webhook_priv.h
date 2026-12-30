#pragma once

#include "services/ai/coding/context/coding_git_webhook.h"

#include <stddef.h>

void coding_git_webhook_copy_str(char* dst, size_t cap, const char* src);
void coding_git_webhook_copy_json_str(char*       dst,
                                      size_t      cap,
                                      const csilk_json_t* obj,
                                      const char* key);
const char* coding_git_json_str_alias(const csilk_json_t* obj, const char* a, const char* b);
void coding_git_webhook_derive_html_url(coding_git_platform_t platform,
                                        const char*           repo,
                                        bool                  is_pr,
                                        int64_t               number,
                                        char*                 out,
                                        size_t                cap);
bool        coding_git_webhook_parse_github(const csilk_json_t*            payload,
                                            const coding_git_webhook_headers_t* headers,
                                            coding_git_event_t*            out,
                                            char*                          err_buf,
                                            size_t                         err_cap);
bool        coding_git_webhook_parse_gitlab(const csilk_json_t*            payload,
                                            const coding_git_webhook_headers_t* headers,
                                            coding_git_event_t*            out,
                                            char*                          err_buf,
                                            size_t                         err_cap);
bool        coding_git_webhook_parse_gitee(const csilk_json_t*            payload,
                                           const coding_git_webhook_headers_t* headers,
                                           coding_git_event_t*            out,
                                           char*                          err_buf,
                                           size_t                         err_cap);
