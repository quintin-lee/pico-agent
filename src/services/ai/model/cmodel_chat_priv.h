#ifndef PICO_AGENT_CMODEL_CHAT_PRIV_H
#define PICO_AGENT_CMODEL_CHAT_PRIV_H

#include "services/ai/model/cmodel_chat.h"

#include <cmodel/cmodel.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

enum {
    AI_CMODEL_DEFAULT_CONNECT_CAP_MS = 5000,
    AI_CMODEL_POLL_SLICE_MS = 25,
};

typedef struct {
    const char*   name;
    cm_protocol_t protocol;
    const char*   default_base_url;
    const char*   default_model;
    const char*   options_ns;
    bool          require_api_key;
    bool          require_non_empty_key;
} ai_cmodel_spec_t;

typedef struct {
    char*        model;
    int          timeout_ms;
    cm_client_t* client;
} ai_cmodel_entry_t;

struct ai_cmodel_client {
    const ai_cmodel_spec_t* spec;
    char*                   base_url;
    char*                   api_key;
    pthread_mutex_t         mu;
    ai_cmodel_entry_t*      entries;
    size_t                  entry_count;
    size_t                  entry_cap;
};

typedef struct {
    const csilk_ai_chat_request_t* req;
    csilk_ai_chat_response_t*      res;
    ai_cmodel_chat_ext_t*          ext;
    volatile bool*                 cancel_token;
    bool                           stream;
    bool                           done;
    bool                           cancelled;
    bool                           oom;
    cm_status_t                    status;
    size_t                         content_len;
    size_t                         reasoning_len;
    char*                          err_msg;
} ai_cmodel_call_ctx_t;

typedef struct {
    cm_message_t*      cm_msgs;
    cm_content_part_t* cm_parts;
    cm_tool_call_t*    cm_msg_tcs;
    cm_tool_t*         cm_tools;
    char**             schema_strs;
    size_t             schema_count;
    cm_str_view_t*     stop_views;
    char*              prov_opts;
} ai_cmodel_req_buf_t;

/* Exported by cmodel_chat.c */
const ai_cmodel_spec_t* ai_cmodel_priv_find_spec(const char* driver_name);
bool                    ai_cmodel_priv_is_cancelled(volatile bool* cancel_token);
char*                   ai_cmodel_priv_dup_view(cm_str_view_t v);
bool                    ai_cmodel_priv_append_view(char** buf, size_t* len, cm_str_view_t chunk);
char*                   ai_cmodel_priv_format_error(cm_status_t status, const cm_error_t* err);

/* Exported by cmodel_chat_codec.c */
int  ai_cmodel_priv_build_request(const ai_cmodel_spec_t*        spec,
                                  const char*                    model,
                                  const csilk_ai_chat_request_t* req,
                                  const ai_cmodel_chat_ext_t*    ext,
                                  cm_chat_request_t*             out_cm_req,
                                  ai_cmodel_req_buf_t*           out_buf,
                                  char**                         out_err_msg);
void ai_cmodel_priv_free_request_buf(ai_cmodel_req_buf_t* buf);

cm_stream_action_t ai_cmodel_priv_on_stream_event(const cm_event_t* event, void* userdata);
void               ai_cmodel_priv_on_async_done(cm_request_t*             request,
                                                cm_status_t               status,
                                                const cm_chat_response_t* response,
                                                const cm_error_t*         error,
                                                void*                     userdata);

#endif /* PICO_AGENT_CMODEL_CHAT_PRIV_H */
