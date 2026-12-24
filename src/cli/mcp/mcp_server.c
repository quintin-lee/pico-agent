#include "cli/mcp/mcp_server_priv.h"
#include "cli/exec/coding_cli.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"

#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/runtime/loop.h"

#include "csilk/csilk.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

pthread_mutex_t mcp_s_stdout_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mcp_s_call_lock = PTHREAD_MUTEX_INITIALIZER;
bool            mcp_s_call_running = false;
volatile bool   mcp_s_call_cancel = false;
char            mcp_s_active_id[128] = {0};
pthread_t       mcp_s_call_thread;
bool            mcp_s_call_thread_valid = false;

void
mcp_id_node_key(const csilk_json_t* id_node, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!id_node || csilk_json_is_null(id_node)) {
        return;
    }
    if (csilk_json_is_string(id_node)) {
        const char* s = csilk_json_string_value(id_node);
        snprintf(out, cap, "s:%s", s ? s : "");
    } else if (csilk_json_is_number(id_node)) {
        snprintf(out, cap, "n:%lld", (long long)csilk_json_as_int64(id_node, 0));
    }
}



void
mcp_send_json_line(const csilk_json_t* obj)
{
    size_t len = 0;
    char*  raw = csilk_json_serialize(obj, &len);
    if (!raw) {
        return;
    }
    pthread_mutex_lock(&mcp_s_stdout_lock);
    fwrite(raw, 1, len, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    pthread_mutex_unlock(&mcp_s_stdout_lock);
    free(raw);
}


void
mcp_send_notification(const char* method, csilk_json_t* params)
{
    csilk_json_t* n = csilk_json_object();
    csilk_json_add_string(n, "jsonrpc", "2.0");
    csilk_json_add_string(n, "method", method ? method : "");
    csilk_json_add_object(n, "params", params ? params : csilk_json_object());
    mcp_send_json_line(n);
    csilk_json_free(n);
}



void
mcp_emit_event(mcp_prog_ctx_t* pc, const char* kind, const char* detail)
{
    if (!pc) {
        return;
    }
    pc->step++;
    csilk_json_t* np = csilk_json_object();
    csilk_json_add_string(np, "level", "info");
    csilk_json_add_string(np, "logger", "pico-agent");
    csilk_json_t* data = csilk_json_object();
    csilk_json_add_string(data, "session_id", pc->session_id);
    csilk_json_add_string(data, "event", kind ? kind : "event");
    csilk_json_add_string(data, "detail", detail ? detail : "");
    csilk_json_add_object(np, "data", data);
    mcp_send_notification("notifications/message", np);

    if (pc->progress_token) {
        csilk_json_t* pp = csilk_json_object();
        csilk_json_add_object(pp, "progressToken", csilk_json_copy(pc->progress_token));
        csilk_json_add_int(pp, "progress", pc->step);
        csilk_json_add_string(pp, "message", detail ? detail : "");
        mcp_send_notification("notifications/progress", pp);
    }
}

void
mcp_on_tool_call(const char* id, const char* name, const char* args_json, void* udata)
{
    (void)id;
    char summary[256] = {0};
    pico_cli_format_tool_call(name ? name : "tool", args_json ? args_json : "{}", summary, sizeof(summary));
    mcp_emit_event((mcp_prog_ctx_t*)udata, "tool_call", summary[0] ? summary : (name ? name : "tool"));
}

void
mcp_on_tool_result(const char* id, const char* name, const char* result_json, void* udata)
{
    (void)id;
    (void)result_json;
    mcp_emit_event((mcp_prog_ctx_t*)udata, "tool_result", name ? name : "tool");
}

