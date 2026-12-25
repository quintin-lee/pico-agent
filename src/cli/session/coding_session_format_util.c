#include "cli/session/coding_session_priv.h"

#include "application/ai/config_provider.h"
#include "common/db.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/model/provider.h"
#include "services/ai/runtime/loop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PICO_OSC52_MAX_BYTES     65536

/* -------------------------------------------------------------------------- */
/* Formatting, git summary, export, OSC52, model/provider checks              */
/* -------------------------------------------------------------------------- */

size_t
pico_cli_estimate_history_tokens(const csilk_json_t* history)
{
    return coding_compact_estimate_history_tokens(history);
}

void
pico_cli_format_models_list(const char* active_provider,
                            const char* active_model,
                            char*       out,
                            size_t      cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    ai_config_t* cfg = ai_config_acquire();
    if (!cfg || cfg->provider_count <= 0) {
        if (cfg) {
            ai_config_release(cfg);
        }
        snprintf(out, cap, "No AI providers configured.");
        return;
    }

    const char* eff_prov = (active_provider && active_provider[0])
                               ? active_provider
                               : cfg->default_provider;
    const char* eff_model = (active_model && active_model[0])
                                ? active_model
                                : cfg->default_model;

    pico_cs_buf_t sb = {0};
    pico_cs_buf_append(&sb, "Configured providers & models:\n");
    for (int i = 0; i < cfg->provider_count; i++) {
        const ai_provider_t* p = &cfg->providers[i];
        bool                 is_p = (eff_prov && strcmp(p->id, eff_prov) == 0);
        char                 hdr[256];
        snprintf(hdr,
                 sizeof(hdr),
                 "  %s %s (%s)\n",
                 is_p ? "*" : " ",
                 p->id,
                 ai_provider_resolve_driver(p));
        pico_cs_buf_append(&sb, hdr);
        for (int j = 0; j < p->model_count; j++) {
            const char* m = p->models[j];
            if (!m || !m[0]) {
                continue;
            }
            bool is_m = is_p && eff_model && strcmp(m, eff_model) == 0;
            char line[256];
            snprintf(line, sizeof(line), "      %s %s/%s\n", is_m ? "*" : "-", p->id, m);
            pico_cs_buf_append(&sb, line);
        }
    }
    ai_config_release(cfg);

    snprintf(out, cap, "%s", sb.data ? sb.data : "");
    free(sb.data);
}

bool
pico_cli_check_provider_ready(const char* provider_override,
                              char*       out_provider,
                              size_t      prov_cap,
                              char*       out_model,
                              size_t      model_cap,
                              char*       out_warn,
                              size_t      warn_cap)
{
    if (out_provider && prov_cap > 0) {
        out_provider[0] = '\0';
    }
    if (out_model && model_cap > 0) {
        out_model[0] = '\0';
    }
    if (out_warn && warn_cap > 0) {
        out_warn[0] = '\0';
    }

    ai_config_t* cfg = ai_config_acquire();
    if (!cfg) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "No AI config loaded. Create config/ai.json or ~/.pico-agent/ai.json, or pass --config.");
        }
        return false;
    }

    ai_provider_t* prov = NULL;
    if (provider_override && provider_override[0]) {
        prov = ai_config_find_provider(cfg, provider_override);
    }
    if (!prov) {
        prov = ai_config_default_provider(cfg);
    }
    if (!prov) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "Default AI provider '%s' not found in config.",
                     (provider_override && provider_override[0]) ? provider_override
                                                                 : cfg->default_provider);
        }
        ai_config_release(cfg);
        return false;
    }

    if (out_provider && prov_cap > 0) {
        snprintf(out_provider, prov_cap, "%s", prov->id);
    }
    if (out_model && model_cap > 0) {
        const char* m = cfg->default_model[0]
                            ? cfg->default_model
                            : ((prov->models && prov->model_count > 0 && prov->models[0])
                                   ? prov->models[0]
                                   : "");
        snprintf(out_model, model_cap, "%s", m);
    }

    const char* dname = ai_provider_resolve_driver(prov);
    bool        is_ollama = (strcmp(dname, "ollama") == 0);
    char        key_buf[512] = {0};
    bool        has_key = (ai_provider_resolve_api_key(prov, key_buf, sizeof(key_buf)) == 0);
    explicit_bzero(key_buf, sizeof(key_buf));

    ai_config_release(cfg);

    if (!has_key && !is_ollama) {
        if (out_warn && warn_cap > 0) {
            snprintf(out_warn,
                     warn_cap,
                     "Provider '%s' has no API key configured. Set AI_API_KEY env var or api_key in ai.json.",
                     prov->id);
        }
        return false;
    }
    return true;
}

void
pico_cli_fire_notify(const char* notify_cmd,
                     const char* session_id,
                     const char* workspace_root,
                     const char* status,
                     int         total_tokens,
                     const char* last_message,
                     bool        wait_bounded)
{
    if (!notify_cmd || !notify_cmd[0]) {
        return;
    }
    csilk_json_t* obj = csilk_json_object();
    csilk_json_add_string(obj, "event", "turn_complete");
    csilk_json_add_string(obj, "session_id", session_id ? session_id : "");
    csilk_json_add_string(obj, "workspace", workspace_root ? workspace_root : "");
    csilk_json_add_string(obj, "status", status ? status : "ok");
    csilk_json_add_number(obj, "total_tokens", (double)total_tokens);
    char snip[513] = {0};
    if (last_message && last_message[0]) {
        size_t len = strlen(last_message);
        if (len > 512) {
            len = 512;
            while (len > 0 && ((unsigned char)last_message[len] & 0xC0) == 0x80) {
                len--;
            }
        }
        memcpy(snip, last_message, len);
        snip[len] = '\0';
    }
    csilk_json_add_string(obj, "last_message", snip);
    char* payload = csilk_json_serialize(obj, NULL);
    csilk_json_free(obj);
    if (!payload) {
        return;
    }

    char cmd_copy[512];
    snprintf(cmd_copy, sizeof(cmd_copy), "%s", notify_cmd);

    pid_t pid = fork();
    if (pid == 0) {
        (void)setsid();
        if (!wait_bounded) {
            pid_t gc = fork();
            if (gc > 0) {
                _exit(0);
            }
            if (gc < 0) {
                _exit(127);
            }
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execl("/bin/sh", "sh", "-c", cmd_copy, "pico-notify", payload, (char*)NULL);
        _exit(127);
    }
    free(payload);

    if (pid > 0 && !wait_bounded) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    } else if (pid > 0 && wait_bounded) {
        int st = 0;
        for (int i = 0; i < 30; i++) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || w < 0) {
                break;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L};
            nanosleep(&ts, NULL);
        }
    }
}
