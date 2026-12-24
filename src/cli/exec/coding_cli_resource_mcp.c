#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/model/vision.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/ai_tools.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>

int
pico_cli_run_mcp(int argc, char** argv)
{
    if (argc > 0 && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        printf("Usage:\n"
               "  pico-agent mcp [list] [--cwd <dir>]\n"
               "  pico-agent mcp add <name> [--env KEY=VAL]... [--header \"K: V\"]... [--bearer-env VAR] [--timeout <ms>] --url <url>\n"
               "  pico-agent mcp add <name> [--env KEY=VAL]... [--timeout <ms>] [--] <command> [args...]\n"
               "  pico-agent mcp get <name> [-C <dir>] [--json]\n"
               "  pico-agent mcp enable <name>\n"
               "  pico-agent mcp disable <name>\n"
               "  pico-agent mcp remove <name>\n"
               "  pico-agent mcp test <name> [--cwd <dir>]\n"
               "  pico-agent mcp tools <name> [-C <dir>] [--json]\n"
               "  pico-agent mcp resources [name] [-C <dir>] [--json]\n"
               "  pico-agent mcp read-resource <name> <uri> [-C <dir>]\n");
        return 0;
    }

    const char* sub = (argc > 0) ? argv[0] : "list";
    if (strcmp(sub, "list") == 0) {
        const char* cwd = ".";
        for (int i = 1; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        coding_local_mcp_server_info_t items[32];
        size_t                         n = coding_local_mcp_list_servers(ws_real, items, 32);
        if (n == 0) {
            printf("No local MCP servers configured.\n");
            return 0;
        }
        for (size_t i = 0; i < n; i++) {
            printf("%-18s %-6s %-8s %s\n",
                   items[i].name,
                   items[i].transport,
                   items[i].enabled ? "enabled" : "disabled",
                   items[i].target);
        }
        return 0;
    }

    if (strcmp(sub, "add") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent mcp add <name> [--env K=V] [--header 'K: V'] [--bearer-env VAR] [--timeout ms] (--url <url> | <command> [args...])\n");
            return 1;
        }
        const char* name = argv[1];
        const char* env_kvs[16];
        size_t      env_cnt = 0;
        const char* hdr_kvs[16];
        char        bearer_buf[16][256];
        size_t      hdr_cnt = 0;
        int         timeout_ms = 15000;
        const char* url = NULL;
        int         cmd_idx = 2;
        while (cmd_idx < argc) {
            const char* a = argv[cmd_idx];
            if (strcmp(a, "--") == 0) {
                cmd_idx++;
                break;
            } else if (strcmp(a, "--env") == 0 && cmd_idx + 1 < argc) {
                if (env_cnt < 16) {
                    env_kvs[env_cnt++] = argv[++cmd_idx];
                } else {
                    cmd_idx++;
                }
            } else if (strcmp(a, "--header") == 0 && cmd_idx + 1 < argc) {
                if (hdr_cnt < 16) {
                    hdr_kvs[hdr_cnt++] = argv[++cmd_idx];
                } else {
                    cmd_idx++;
                }
            } else if (strcmp(a, "--bearer-env") == 0 && cmd_idx + 1 < argc) {
                const char* vname = argv[++cmd_idx];
                if (hdr_cnt < 16 && vname && vname[0]) {
                    snprintf(bearer_buf[hdr_cnt], sizeof(bearer_buf[0]), "Authorization: Bearer ${%s}", vname);
                    hdr_kvs[hdr_cnt] = bearer_buf[hdr_cnt];
                    hdr_cnt++;
                }
            } else if (strcmp(a, "--timeout") == 0 && cmd_idx + 1 < argc) {
                timeout_ms = atoi(argv[++cmd_idx]);
            } else if (strcmp(a, "--url") == 0 && cmd_idx + 1 < argc) {
                url = argv[++cmd_idx];
            } else {
                break;
            }
            cmd_idx++;
        }
        char err_buf[256] = {0};
        if (url && url[0]) {
            if (coding_local_mcp_add_server_ex(name, url, NULL, 0, true, env_kvs, env_cnt, hdr_kvs, hdr_cnt, timeout_ms, err_buf, sizeof(err_buf)) != 0) {
                fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add MCP server");
                return 1;
            }
            printf("Added HTTP MCP server '%s' (%s)\n", name, url);
            return 0;
        }
        if (cmd_idx >= argc) {
            fprintf(stderr, "Error: command or --url is required\n");
            return 1;
        }
        const char*        cmd = argv[cmd_idx];
        const char* const* args = (cmd_idx + 1 < argc) ? (const char* const*)(argv + cmd_idx + 1) : NULL;
        size_t             arg_cnt = (cmd_idx + 1 < argc) ? (size_t)(argc - (cmd_idx + 1)) : 0;
        if (coding_local_mcp_add_server_ex(name, cmd, args, arg_cnt, false, env_kvs, env_cnt, hdr_kvs, hdr_cnt, timeout_ms, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to add MCP server");
            return 1;
        }
        printf("Added stdio MCP server '%s' (%s)\n", name, cmd);
        return 0;
    }

    if (strcmp(sub, "get") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp get <name> [-C <dir>] [--json]\n");
            return 1;
        }
        const char* name = argv[1];
        const char* cwd = ".";
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        char* json = coding_local_mcp_get_server_json(ws_real, name);
        if (!json) {
            fprintf(stderr, "Error: MCP server '%s' not found\n", name);
            return 1;
        }
        printf("%s\n", json);
        free(json);
        return 0;
    }

    if (strcmp(sub, "enable") == 0 || strcmp(sub, "disable") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp %s <name>\n", sub);
            return 1;
        }
        bool en = (strcmp(sub, "enable") == 0);
        char err_buf[256] = {0};
        if (coding_local_mcp_set_enabled(argv[1], en, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to toggle MCP server");
            return 1;
        }
        printf("%s MCP server '%s'\n", en ? "Enabled" : "Disabled", argv[1]);
        return 0;
    }

    if (strcmp(sub, "remove") == 0 || strcmp(sub, "rm") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp remove <name>\n");
            return 1;
        }
        char err_buf[256] = {0};
        if (coding_local_mcp_remove_server(argv[1], err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to remove MCP server");
            return 1;
        }
        printf("Removed MCP server '%s'\n", argv[1]);
        return 0;
    }

    if (strcmp(sub, "test") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp test <name> [--cwd <dir>]\n");
            return 1;
        }
        const char* name = argv[1];
        const char* cwd = ".";
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        size_t tcnt = 0;
        char   err_buf[256] = {0};
        if (coding_local_mcp_test_server(ws_real, name, &tcnt, err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "MCP test failed");
            return 1;
        }
        printf("MCP server '%s' OK (%zu tool(s) discovered)\n", name, tcnt);
        return 0;
    }

    if (strcmp(sub, "tools") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp tools <name> [-C <dir>] [--json]\n");
            return 1;
        }
        const char* name = argv[1];
        const char* cwd = ".";
        bool        as_json = false;
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        char   names[64][128];
        size_t tcnt = coding_local_mcp_list_server_tools(ws_real, name, names, 64);
        if (as_json) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "server", name);
            csilk_json_t* arr = csilk_json_array();
            for (size_t i = 0; i < tcnt; i++) {
                csilk_json_array_append(arr, csilk_json_string_new(names[i]));
            }
            csilk_json_add_array(o, "tools", arr);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
            return 0;
        }
        if (tcnt == 0) {
            printf("No tools discovered for MCP server '%s'.\n", name);
            return 0;
        }
        for (size_t i = 0; i < tcnt; i++) {
            printf("%s\n", names[i]);
        }
        return 0;
    }

    if (strcmp(sub, "resources") == 0) {
        const char* server_filter = NULL;
        const char* cwd = ".";
        bool        as_json = false;
        for (int i = 1; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            } else if (argv[i][0] != '-' && !server_filter) {
                server_filter = argv[i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        char  err_buf[256] = {0};
        char* rjson = coding_local_mcp_list_resources(ws_real, server_filter, err_buf, sizeof(err_buf));
        if (!rjson) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to list MCP resources");
            return 1;
        }
        if (as_json) {
            printf("%s\n", rjson);
            free(rjson);
            return 0;
        }
        csilk_json_t* doc = csilk_json_parse(rjson);
        free(rjson);
        const csilk_json_t* items = doc ? csilk_json_get_array(doc, "resources") : NULL;
        size_t cnt = items ? csilk_json_array_size(items) : 0;
        if (cnt == 0) {
            printf("No MCP resources found.\n");
        } else {
            for (size_t i = 0; i < cnt; i++) {
                const csilk_json_t* it = csilk_json_array_get(items, i);
                const char* sv = it ? csilk_json_get_string(it, "server") : "";
                const char* uri = it ? csilk_json_get_string(it, "uri") : "";
                const char* nm = it ? csilk_json_get_string(it, "name") : "";
                const char* mt = it ? csilk_json_get_string(it, "mimeType") : "";
                printf("%-16s  %s  %s%s%s\n",
                       sv ? sv : "",
                       uri ? uri : "",
                       nm ? nm : "",
                       (mt && mt[0]) ? "  " : "",
                       mt ? mt : "");
            }
        }
        csilk_json_free(doc);
        return 0;
    }

    if (strcmp(sub, "read-resource") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent mcp read-resource <server> <uri> [-C <dir>]\n");
            return 1;
        }
        const char* srv_name = argv[1];
        const char* uri = argv[2];
        const char* cwd = ".";
        for (int i = 3; i < argc; i++) {
            if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        char  err_buf[256] = {0};
        char* body = coding_local_mcp_read_resource(ws_real, srv_name, uri, err_buf, sizeof(err_buf));
        if (!body) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to read MCP resource");
            return 1;
        }
        printf("%s\n", body);
        free(body);
        return 0;
    }

    if (strcmp(sub, "login") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp login <name> [--scopes <s1,s2>] [--timeout <sec>] [-C <dir>]\n");
            return 1;
        }
        const char* srv_name = argv[1];
        const char* scopes = NULL;
        const char* cwd = ".";
        int         timeout_sec = 120;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--scopes") == 0 && i + 1 < argc) {
                scopes = argv[++i];
            } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
                timeout_sec = atoi(argv[++i]);
            } else if ((strcmp(argv[i], "--cwd") == 0 || strcmp(argv[i], "-C") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        char auth_url[2048] = {0};
        char login_id[64] = {0};
        char err_buf[256] = {0};
        coding_mcp_oauth_pending_t* pending = NULL;
        if (coding_local_mcp_oauth_start_login(ws_real,
                                               srv_name,
                                               scopes,
                                               "auto",
                                               auth_url,
                                               sizeof(auth_url),
                                               login_id,
                                               sizeof(login_id),
                                               &pending,
                                               err_buf,
                                               sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to start MCP OAuth login");
            return 1;
        }
        printf("Open this URL to authorize MCP server '%s':\n%s\n", srv_name, auth_url);
        fflush(stdout);
        int lrc = coding_local_mcp_oauth_await_login(pending, timeout_sec, err_buf, sizeof(err_buf));
        coding_local_mcp_oauth_pending_free(pending);
        if (lrc != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "MCP OAuth login failed");
            return 1;
        }
        printf("MCP OAuth login succeeded for '%s'.\n", srv_name);
        return 0;
    }

    if (strcmp(sub, "logout") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent mcp logout <name>\n");
            return 1;
        }
        char err_buf[256] = {0};
        if (coding_local_mcp_oauth_logout(argv[1], err_buf, sizeof(err_buf)) != 0) {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to clear MCP OAuth token");
            return 1;
        }
        printf("Cleared MCP OAuth token for '%s'.\n", argv[1]);
        return 0;
    }

    fprintf(stderr, "Unknown mcp subcommand: %s\n", sub);
    return 1;
}

