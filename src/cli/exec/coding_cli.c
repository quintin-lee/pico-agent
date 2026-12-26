#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config_priv.h"

#include "cli/session/coding_session_store.h"
#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/model/provider.h"
#include "services/ai/policy/permission.h"
#include "services/ai/tools/registry.h"
#include "services/ai/trace/otel.h"

#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

volatile bool g_cli_cancel = false;
bool          g_cli_codex_events = false;
bool          g_cli_verbose = false;
char          g_cli_thread_id[64] = {0};

void
coding_cli_sigint_handler(int sig)
{
    (void)sig;
    g_cli_cancel = true;
}

static bool
file_readable(const char* path)
{
    return path && path[0] && access(path, R_OK) == 0;
}

bool
coding_cli_shell_escape_single_quoted(const char* src, char* out, size_t cap)
{
    if (!src || !out || cap < 3) {
        return false;
    }
    size_t pos = 0;
    out[pos++] = '\'';
    for (const char* p = src; *p; p++) {
        if (*p == '\'') {
            if (pos + 4 >= cap) {
                return false;
            }
            memcpy(out + pos, "'\\''", 4);
            pos += 4;
        } else {
            if (pos + 1 >= cap) {
                return false;
            }
            out[pos++] = *p;
        }
    }
    if (pos + 2 > cap) {
        return false;
    }
    out[pos++] = '\'';
    out[pos] = '\0';
    return true;
}

int
pico_local_runtime_init(const char* explicit_config_path, char* err_buf, size_t err_cap)
{
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "curl_global_init failed");
        }
        return -1;
    }

    char resolved_cfg[PATH_MAX] = {0};
    bool explicit_cfg = false;
    if (explicit_config_path && explicit_config_path[0]) {
        if (!file_readable(explicit_config_path)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "config file not readable: %s", explicit_config_path);
            }
            curl_global_cleanup();
            return -1;
        }
        snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", explicit_config_path);
        explicit_cfg = true;
    } else {
        const char* env_cfg = getenv("AI_CONFIG");
        if (env_cfg && file_readable(env_cfg)) {
            snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", env_cfg);
            explicit_cfg = true;
        } else {
            const char* home = getenv("HOME");
            if (home && home[0]) {
                char candidate[PATH_MAX];
                if (snprintf(candidate, sizeof(candidate), "%s/.pico-agent/ai.json", home) <
                        (int)sizeof(candidate) &&
                    file_readable(candidate)) {
                    snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", candidate);
                }
            }
            if (!resolved_cfg[0] && file_readable("config/ai.json")) {
                snprintf(resolved_cfg, sizeof(resolved_cfg), "config/ai.json");
            }
            if (!resolved_cfg[0]) {
                char exe_path[PATH_MAX];
                ssize_t elen = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
                if (elen > 0) {
                    exe_path[elen] = '\0';
                    char* slash = strrchr(exe_path, '/');
                    if (slash && slash != exe_path) {
                        *slash = '\0';
                        char exe_cfg[PATH_MAX];
                        if (snprintf(exe_cfg, sizeof(exe_cfg), "%s/config/ai.json", exe_path) <
                                (int)sizeof(exe_cfg) &&
                            file_readable(exe_cfg)) {
                            snprintf(resolved_cfg, sizeof(resolved_cfg), "%s", exe_cfg);
                        }
                    }
                }
            }
        }
    }

    if (resolved_cfg[0]) {
        setenv("AI_CONFIG", resolved_cfg, 1);
    }

    ai_config_provider_init(NULL);
    if (!explicit_cfg) {
        const char* env_key = getenv("AI_API_KEY");
        if (!env_key || !env_key[0]) {
            env_key = getenv("OPENAI_API_KEY");
        }
        char auth_prov[64] = {0};
        char auth_key[512] = {0};
        char auth_url[512] = {0};
        char auth_model[128] = {0};
        bool loaded_auth = false;
        if (!env_key || !env_key[0]) {
            const char* pref_prov = getenv("AI_PROVIDER");
            if (pico_coding_auth_load((pref_prov && pref_prov[0]) ? pref_prov : NULL,
                                      auth_prov,
                                      sizeof(auth_prov),
                                      auth_key,
                                      sizeof(auth_key),
                                      auth_url,
                                      sizeof(auth_url),
                                      auth_model,
                                      sizeof(auth_model)) == 0) {
                setenv("AI_API_KEY", auth_key, 0);
                loaded_auth = true;
            }
        }
        const char* env_endpoint = getenv("AI_API_ENDPOINT");
        if (!env_endpoint || !env_endpoint[0]) {
            env_endpoint = getenv("OPENAI_BASE_URL");
        }
        if ((!env_endpoint || !env_endpoint[0]) && loaded_auth && auth_url[0]) {
            env_endpoint = auth_url;
        }
        const char* env_model = getenv("AI_MODEL");
        if ((!env_model || !env_model[0]) && loaded_auth && auth_model[0]) {
            env_model = auth_model;
        }
        if ((env_endpoint && env_endpoint[0]) || (env_model && env_model[0])) {
            ai_config_provider_apply_env_overrides(env_endpoint, env_model);
        }
    }
    ai_tool_registry_init();
    ai_permission_set_user_role(1, AI_USER_ROLE_ADMIN);
    ai_provider_set_local_runtime_default(true);
    (void)pico_cli_store_init();
    return 0;
}

void
pico_local_runtime_shutdown(void)
{
    pico_cli_store_shutdown();
    ai_provider_set_local_runtime_default(false);
    ai_otel_flush_and_shutdown(2000);
    coding_subagent_shutdown_all();
    coding_bg_proc_stop_all();
    coding_local_mcp_invalidate_cache();
    coding_hooks_clear();
    coding_exec_policy_clear_rules();
    coding_shell_env_policy_reset();
    ai_config_provider_shutdown();
    curl_global_cleanup();
}

char*
coding_cli_read_stdin_all(void)
{
    size_t cap = 4096;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        return NULL;
    }
    for (;;) {
        if (len + 1024 > cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, 1024, stdin);
        len += n;
        if (n < 1024) {
            break;
        }
    }
    buf[len] = '\0';
    return buf;
}

void
coding_cli_truncate_history_to(csilk_json_t** history_ptr, size_t keep_len)
{
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        return;
    }
    size_t n = csilk_json_array_size(*history_ptr);
    if (keep_len >= n) {
        return;
    }
    csilk_json_t* next = csilk_json_array();
    for (size_t i = 0; i < keep_len; i++) {
        csilk_json_t* item = csilk_json_array_get(*history_ptr, i);
        if (item) {
            csilk_json_array_append(next, csilk_json_copy(item));
        }
    }
    csilk_json_free(*history_ptr);
    *history_ptr = next;
}

void
coding_cli_pop_trailing_user_msg(csilk_json_t** history_ptr)
{
    if (!history_ptr || !*history_ptr || !csilk_json_is_array(*history_ptr)) {
        return;
    }
    size_t n = csilk_json_array_size(*history_ptr);
    if (n == 0) {
        return;
    }
    csilk_json_t* last = csilk_json_array_get(*history_ptr, n - 1);
    const char*   role = last ? csilk_json_get_string(last, "role") : NULL;
    if (role && strcmp(role, "user") == 0) {
        coding_cli_truncate_history_to(history_ptr, n - 1);
    }
}

void
coding_cli_shell_print_chunk(const char* stream, const char* chunk, void* udata)
{
    (void)udata;
    if (!chunk || !chunk[0]) {
        return;
    }
    FILE* out = (stream && strcmp(stream, "stderr") == 0) ? stderr : stdout;
    fputs(chunk, out);
    fflush(out);
}

void
coding_cli_plain_save_session(const char*          session_id,
                   const char*          workspace_root,
                   const char*          provider,
                   const char*          model,
                   ai_sandbox_mode_t    sandbox,
                   ai_approval_policy_t approval,
                   int                  total_tokens,
                   double               total_cost,
                   const csilk_json_t*  history)
{
    if (!history || csilk_json_array_size(history) == 0) {
        return;
    }
    pico_cli_session_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    snprintf(meta.id, sizeof(meta.id), "%s", session_id);
    snprintf(meta.workspace_root, sizeof(meta.workspace_root), "%s", workspace_root);
    snprintf(meta.provider, sizeof(meta.provider), "%s", provider ? provider : "");
    snprintf(meta.model, sizeof(meta.model), "%s", model ? model : "");
    meta.sandbox = sandbox;
    meta.approval = approval;
    meta.updated_at = (int64_t)time(NULL);
    meta.total_tokens = total_tokens;
    meta.total_cost = total_cost;
    pico_cli_session_save(&meta, history);
}

char*
coding_cli_read_file_text_simple(const char* path)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0 || sz > 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    char* buf = (char*)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    buf[got] = '\0';
    return buf;
}

int
coding_cli_write_output_file_atomic(const char* path, const char* content)
{
    if (!path || !path[0]) {
        return -1;
    }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp-%ld", path, (long)getpid()) >= (int)sizeof(tmp)) {
        return -1;
    }
    FILE* fp = fopen(tmp, "wb");
    if (!fp) {
        return -1;
    }
    size_t len = content ? strlen(content) : 0;
    size_t w = len > 0 ? fwrite(content, 1, len, fp) : 0;
    if (fclose(fp) != 0 || w != len) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

bool
coding_cli_get_pico_home(char* out, size_t cap)
{
    const char* env_home = getenv("PICO_AGENT_HOME");
    if (env_home && env_home[0]) {
        return snprintf(out, cap, "%s", env_home) < (int)cap;
    }
    const char* home = getenv("HOME");
    if (home && home[0]) {
        return snprintf(out, cap, "%s/.pico-agent", home) < (int)cap;
    }
    return false;
}

int
coding_cli_ensure_dir(const char* path)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    return (mkdir(tmp, 0700) == 0 || errno == EEXIST) ? 0 : -1;
}
