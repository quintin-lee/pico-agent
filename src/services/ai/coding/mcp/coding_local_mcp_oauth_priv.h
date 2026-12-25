#pragma once

#include "services/ai/coding/mcp/coding_local_mcp_priv.h"

#include <stddef.h>

struct coding_mcp_oauth_pending_s {
    char server_name[128];
    char login_id[64];
    char redirect_uri[256];
    char token_endpoint[512];
    char auth_endpoint[512];
    char resource_url[512];
    char client_id[256];
    char client_secret[256];
    char code_verifier[128];
    char state[64];
    char scopes[256];
    int  listen_fd;
};

char* coding_lmcp_oauth_priv_http_req(const char* url,
                                      const char* post_body,
                                      const char* content_type,
                                      long*       out_code);
void  coding_lmcp_oauth_priv_url_encode(const char* src, char* out, size_t cap);
int   coding_lmcp_oauth_priv_save_token_entry(const char*         server_name,
                                              const csilk_json_t* entry);
