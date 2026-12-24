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
pico_cli_run_sessions(int argc, char** argv)
{
    if (argc > 0 && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        printf("Usage:\n"
               "  pico-agent sessions [list] [-C <dir>] [--all] [--json]\n"
               "  pico-agent sessions search <query> [-C <dir>] [--all] [--json]\n"
               "  pico-agent sessions show <id> [--json]\n"
               "  pico-agent sessions rename <id> <title>\n"
               "  pico-agent sessions delete <id>\n"
               "  pico-agent sessions export <id> [out.md]\n"
               "  pico-agent sessions prune [--days <N>] [--keep <N>] [-C <dir>] [--all] [--dry-run] [--json]\n");
        return 0;
    }

    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    int         arg_i = (argc > 0 && argv[0][0] != '-') ? 1 : 0;

    if (strcmp(sub, "list") == 0) {
        const char* cwd = ".";
        const char* branch_filter = NULL;
        bool        show_all = false;
        bool        as_json = false;
        for (int i = arg_i; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--branch") == 0 && i + 1 < argc) {
                branch_filter = argv[++i];
            } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
                show_all = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_cli_session_meta_t items[64];
        int n = pico_cli_session_list(show_all ? NULL : ws_real, items, 64);
        if (n < 0) {
            n = 0;
        }
        if (branch_filter && branch_filter[0]) {
            int kept = 0;
            for (int i = 0; i < n; i++) {
                if (strcmp(items[i].git_branch, branch_filter) == 0) {
                    if (kept != i) {
                        items[kept] = items[i];
                    }
                    kept++;
                }
            }
            n = kept;
        }
        if (as_json) {
            csilk_json_t* arr = csilk_json_array();
            for (int i = 0; i < n; i++) {
                csilk_json_t* o = csilk_json_object();
                csilk_json_add_string(o, "id", items[i].id);
                csilk_json_add_string(o, "title", items[i].title);
                csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
                csilk_json_add_string(o, "model", items[i].model);
                if (items[i].git_branch[0]) {
                    csilk_json_add_string(o, "git_branch", items[i].git_branch);
                }
                if (items[i].git_commit[0]) {
                    csilk_json_add_string(o, "git_commit", items[i].git_commit);
                }
                if (items[i].forked_from[0]) {
                    csilk_json_add_string(o, "forked_from", items[i].forked_from);
                }
                csilk_json_add_int(o, "message_count", items[i].message_count);
                csilk_json_add_int(o, "total_tokens", items[i].total_tokens);
                csilk_json_add_int(o, "created_at", items[i].created_at);
                csilk_json_add_int(o, "updated_at", items[i].updated_at);
                csilk_json_array_append(arr, o);
            }
            char* s = csilk_json_serialize_pretty(arr, NULL);
            csilk_json_free(arr);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
            return 0;
        }
        if (n == 0) {
            printf("No saved sessions found.\n");
            return 0;
        }
        for (int i = 0; i < n; i++) {
            if (items[i].git_branch[0]) {
                printf("%-22s  msgs=%-3d  tok=%-7d  [%-12s]  %s\n",
                       items[i].id,
                       items[i].message_count,
                       items[i].total_tokens,
                       items[i].git_branch,
                       items[i].title[0] ? items[i].title : "(untitled)");
            } else {
                printf("%-22s  msgs=%-3d  tok=%-7d  %s\n",
                       items[i].id,
                       items[i].message_count,
                       items[i].total_tokens,
                       items[i].title[0] ? items[i].title : "(untitled)");
            }
        }
        return 0;
    }

    if (strcmp(sub, "search") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions search <query> [-C <dir>] [--all] [--json]\n");
            return 1;
        }
        const char* query = argv[1];
        const char* cwd = ".";
        bool        show_all = false;
        bool        as_json = false;
        for (int i = 2; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
                show_all = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_cli_session_meta_t items[64];
        int n = pico_cli_session_list(show_all ? NULL : ws_real, items, 64);
        if (n < 0) n = 0;

        csilk_json_t* arr = as_json ? csilk_json_array() : NULL;
        int matched = 0;
        for (int i = 0; i < n; i++) {
            const char* matched_in = NULL;
            if (strcasestr(items[i].title, query) != NULL) {
                matched_in = "title";
            } else if (strcasestr(items[i].id, query) != NULL) {
                matched_in = "id";
            } else if (strcasestr(items[i].workspace_root, query) != NULL) {
                matched_in = "workspace";
            } else {
                pico_cli_session_meta_t m2;
                csilk_json_t*           hist = NULL;
                if (pico_cli_session_load(items[i].id, &m2, &hist) == 0 && hist) {
                    size_t mc = csilk_json_array_size(hist);
                    for (size_t mi = 0; mi < mc; mi++) {
                        const csilk_json_t* msg = csilk_json_array_get(hist, mi);
                        const char* content = msg ? csilk_json_get_string(msg, "content") : NULL;
                        if (content && strcasestr(content, query) != NULL) {
                            matched_in = "message";
                            break;
                        }
                    }
                }
                csilk_json_free(hist);
            }
            if (!matched_in) {
                continue;
            }
            matched++;
            if (as_json) {
                csilk_json_t* o = csilk_json_object();
                csilk_json_add_string(o, "id", items[i].id);
                csilk_json_add_string(o, "title", items[i].title);
                csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
                csilk_json_add_int(o, "message_count", items[i].message_count);
                csilk_json_add_int(o, "total_tokens", items[i].total_tokens);
                csilk_json_add_int(o, "updated_at", items[i].updated_at);
                csilk_json_add_string(o, "matched_in", matched_in);
                csilk_json_array_append(arr, o);
            } else {
                printf("%-22s  [%s]  msgs=%-3d  %s\n",
                       items[i].id,
                       matched_in,
                       items[i].message_count,
                       items[i].title[0] ? items[i].title : "(untitled)");
            }
        }
        if (as_json) {
            char* s = csilk_json_serialize_pretty(arr, NULL);
            csilk_json_free(arr);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else if (matched == 0) {
            printf("No sessions matching '%s'.\n", query);
        }
        return 0;
    }

    if (strcmp(sub, "prune") == 0) {
        const char* cwd = ".";
        bool        show_all = false;
        bool        dry_run = false;
        bool        as_json = false;
        bool        has_days = false;
        int         days_n = 0;
        bool        has_keep = false;
        int         keep_n = 0;
        for (int i = arg_i; i < argc; i++) {
            if ((strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "--cwd") == 0) && i + 1 < argc) {
                cwd = argv[++i];
            } else if (strcmp(argv[i], "--all") == 0 || strcmp(argv[i], "-a") == 0) {
                show_all = true;
            } else if (strcmp(argv[i], "--dry-run") == 0 || strcmp(argv[i], "-n") == 0) {
                dry_run = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            } else if (strcmp(argv[i], "--days") == 0 && i + 1 < argc) {
                days_n = atoi(argv[++i]);
                has_days = (days_n >= 0);
            } else if (strcmp(argv[i], "--keep") == 0 && i + 1 < argc) {
                keep_n = atoi(argv[++i]);
                has_keep = (keep_n >= 0);
            }
        }
        if (!has_days && !has_keep) {
            fprintf(stderr, "Usage: pico-agent sessions prune [--days <N>] [--keep <N>] [-C <dir>] [--all] [--dry-run] [--json]\n");
            return 1;
        }
        char ws_real[PATH_MAX];
        if (!realpath(cwd, ws_real)) {
            snprintf(ws_real, sizeof(ws_real), "%s", cwd);
        }
        pico_cli_session_meta_t items[128];
        int n = pico_cli_session_list(show_all ? NULL : ws_real, items, 128);
        if (n < 0) n = 0;
        int64_t now = (int64_t)time(NULL);
        csilk_json_t* pruned_ids = as_json ? csilk_json_array() : NULL;
        int pruned_cnt = 0;
        int kept_cnt = 0;
        for (int i = 0; i < n; i++) {
            bool drop = false;
            if (has_keep && i >= keep_n) {
                drop = true;
            }
            if (has_days && items[i].updated_at > 0 &&
                (now - items[i].updated_at) >= (int64_t)days_n * 86400LL) {
                drop = true;
            }
            if (!drop) {
                kept_cnt++;
                continue;
            }
            if (!dry_run) {
                if (pico_cli_session_delete(items[i].id) != 0) {
                    kept_cnt++;
                    continue;
                }
            }
            pruned_cnt++;
            if (as_json) {
                csilk_json_array_append(pruned_ids, csilk_json_string_new(items[i].id));
            }
        }
        if (as_json) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_bool(o, "dry_run", dry_run);
            csilk_json_add_int(o, "pruned_count", pruned_cnt);
            csilk_json_add_int(o, "kept_count", kept_cnt);
            csilk_json_add_array(o, "pruned_ids", pruned_ids);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
        } else {
            printf("%s %d session(s) (kept %d).\n",
                   dry_run ? "Would prune" : "Pruned",
                   pruned_cnt,
                   kept_cnt);
        }
        return 0;
    }

    if (strcmp(sub, "show") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions show <id> [--json]\n");
            return 1;
        }
        const char* sid = argv[1];
        bool        as_json = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--json") == 0) {
                as_json = true;
            }
        }
        pico_cli_session_meta_t meta;
        csilk_json_t*           hist = NULL;
        if (pico_cli_session_load(sid, &meta, &hist) != 0 || !hist) {
            csilk_json_free(hist);
            fprintf(stderr, "Error: session not found: %s\n", sid);
            return 1;
        }
        if (as_json) {
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "id", meta.id);
            csilk_json_add_string(o, "title", meta.title);
            csilk_json_add_string(o, "workspace_root", meta.workspace_root);
            csilk_json_add_string(o, "provider", meta.provider);
            csilk_json_add_string(o, "model", meta.model);
            csilk_json_add_string(o, "sandbox", ai_sandbox_mode_to_string(meta.sandbox));
            csilk_json_add_string(o, "approval", ai_approval_policy_to_string(meta.approval));
            csilk_json_add_int(o, "message_count", meta.message_count);
            csilk_json_add_int(o, "total_tokens", meta.total_tokens);
            csilk_json_add_array(o, "messages", hist);
            char* s = csilk_json_serialize_pretty(o, NULL);
            csilk_json_free(o);
            if (s) {
                printf("%s\n", s);
                free(s);
            }
            return 0;
        }
        printf("id:        %s\ntitle:     %s\nworkspace: %s\nmodel:     %s / %s\nmessages:  %d\ntokens:    %d\n",
               meta.id,
               meta.title[0] ? meta.title : "(untitled)",
               meta.workspace_root,
               meta.provider,
               meta.model,
               meta.message_count,
               meta.total_tokens);
        csilk_json_free(hist);
        return 0;
    }

    if (strcmp(sub, "rename") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: pico-agent sessions rename <id> <title>\n");
            return 1;
        }
        if (pico_cli_session_rename(argv[1], argv[2]) != 0) {
            fprintf(stderr, "Error: failed to rename session: %s\n", argv[1]);
            return 1;
        }
        printf("Renamed session '%s' -> '%s'\n", argv[1], argv[2]);
        return 0;
    }

    if (strcmp(sub, "delete") == 0 || strcmp(sub, "rm") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions delete <id>\n");
            return 1;
        }
        if (pico_cli_session_delete(argv[1]) != 0) {
            fprintf(stderr, "Error: failed to delete session: %s\n", argv[1]);
            return 1;
        }
        printf("Deleted session '%s'\n", argv[1]);
        return 0;
    }

    if (strcmp(sub, "export") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: pico-agent sessions export <id> [out.md]\n");
            return 1;
        }
        pico_cli_session_meta_t meta;
        csilk_json_t*           hist = NULL;
        if (pico_cli_session_load(argv[1], &meta, &hist) != 0 || !hist) {
            csilk_json_free(hist);
            fprintf(stderr, "Error: session not found: %s\n", argv[1]);
            return 1;
        }
        char out_path[PATH_MAX];
        if (argc >= 3 && argv[2][0]) {
            snprintf(out_path, sizeof(out_path), "%s", argv[2]);
        } else {
            snprintf(out_path, sizeof(out_path), "pico-session-%s.md", meta.id);
        }
        int rc = pico_cli_export_markdown(out_path, meta.workspace_root, meta.model, hist);
        csilk_json_free(hist);
        if (rc != 0) {
            fprintf(stderr, "Error: failed to export session to %s\n", out_path);
            return 1;
        }
        printf("Exported session '%s' to %s\n", meta.id, out_path);
        return 0;
    }

    fprintf(stderr, "Unknown sessions subcommand: %s\n", sub);
    return 1;
}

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

int
pico_cli_run_auth(int argc, char** argv)
{
    bool json_out = false;
    const char* sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "status";
    int start = (argc > 0 && argv[0][0] != '-') ? 1 : 0;
    for (int i = start; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json_out = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent auth status [--json]\n");
            return 0;
        }
    }
    if (strcmp(sub, "status") != 0) {
        fprintf(stderr, "Error: unknown auth subcommand '%s' (expected 'status')\n", sub);
        return 1;
    }
    char* s = pico_coding_auth_status_json();
    if (!s) {
        fprintf(stderr, "Error: failed to read auth status\n");
        return 1;
    }
    if (json_out) {
        printf("%s\n", s);
        free(s);
        return 0;
    }
    csilk_json_t* doc = csilk_json_parse(s);
    free(s);
    if (!doc) {
        return 1;
    }
    bool env_set = csilk_json_as_bool(csilk_json_get(doc, "env_api_key_set"), false);
    const char* def_p = csilk_json_get_string(doc, "default_provider");
    const char* af = csilk_json_get_string(doc, "auth_file");
    printf("Auth file:        %s\n", af ? af : "(unset)");
    printf("Env API key set:  %s\n", env_set ? "yes" : "no");
    printf("Default provider: %s\n", (def_p && def_p[0]) ? def_p : "(none)");
    const csilk_json_t* provs = csilk_json_get_array(doc, "providers");
    size_t n = provs ? csilk_json_array_size(provs) : 0;
    if (n == 0) {
        printf("Stored credentials: (none)\n");
    } else {
        printf("Stored credentials (%zu):\n", n);
        for (size_t i = 0; i < n; i++) {
            const csilk_json_t* it = csilk_json_array_get(provs, i);
            const char*         pn = it ? csilk_json_get_string(it, "provider") : "";
            const char*         kp = it ? csilk_json_get_string(it, "key_preview") : "";
            const char*         bu = it ? csilk_json_get_string(it, "base_url") : "";
            const char*         md = it ? csilk_json_get_string(it, "model") : "";
            printf("  - %s  key=%s%s%s%s%s\n",
                   pn ? pn : "",
                   kp ? kp : "",
                   (bu && bu[0]) ? "  base_url=" : "",
                   (bu && bu[0]) ? bu : "",
                   (md && md[0]) ? "  model=" : "",
                   (md && md[0]) ? md : "");
        }
    }
    csilk_json_free(doc);
    return 0;
}

int
pico_cli_run_login(int argc, char** argv)
{
    if (argc > 0 && strcmp(argv[0], "status") == 0) {
        return pico_cli_run_auth(argc, argv);
    }
    bool        with_key_stdin = false;
    const char* provider = "openai";
    const char* base_url = NULL;
    const char* model = NULL;
    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent login [--with-api-key] [--provider <id>] [--base-url <url>] [--model <model>]\n");
            printf("       pico-agent login status [--json]\n");
            return 0;
        } else if (strcmp(a, "--with-api-key") == 0) {
            with_key_stdin = true;
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            provider = argv[++i];
        } else if (strcmp(a, "--base-url") == 0 && i + 1 < argc) {
            base_url = argv[++i];
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            model = argv[++i];
        } else {
            fprintf(stderr, "Error: unknown login option '%s'\n", a);
            return 1;
        }
    }

    char key_buf[512] = {0};
    if (with_key_stdin) {
        if (!fgets(key_buf, sizeof(key_buf), stdin)) {
            fprintf(stderr, "Error: failed to read API key from stdin\n");
            return 1;
        }
    } else {
        FILE* tty = fopen("/dev/tty", "r");
        FILE* tty_out = fopen("/dev/tty", "w");
        if (!tty || !tty_out) {
            if (tty) fclose(tty);
            if (tty_out) fclose(tty_out);
            fprintf(stderr, "Error: no interactive TTY; pass --with-api-key to read key from stdin\n");
            return 1;
        }
        struct termios oldt, newt;
        bool           changed = false;
        if (tcgetattr(fileno(tty), &oldt) == 0) {
            newt = oldt;
            newt.c_lflag &= ~(tcflag_t)ECHO;
            changed = (tcsetattr(fileno(tty), TCSANOW, &newt) == 0);
        }
        fprintf(tty_out, "API key for provider '%s': ", provider);
        fflush(tty_out);
        bool got = (fgets(key_buf, sizeof(key_buf), tty) != NULL);
        if (changed) {
            (void)tcsetattr(fileno(tty), TCSANOW, &oldt);
        }
        fprintf(tty_out, "\n");
        fflush(tty_out);
        fclose(tty);
        fclose(tty_out);
        if (!got) {
            fprintf(stderr, "Error: aborted\n");
            return 1;
        }
    }

    size_t len = strlen(key_buf);
    while (len > 0 && (key_buf[len - 1] == '\n' || key_buf[len - 1] == '\r' ||
                       key_buf[len - 1] == ' ' || key_buf[len - 1] == '\t')) {
        key_buf[--len] = '\0';
    }
    if (len == 0) {
        fprintf(stderr, "Error: API key must not be empty\n");
        return 1;
    }

    char err_buf[256] = {0};
    int  rc = pico_coding_auth_save(provider, key_buf, base_url, model, err_buf, sizeof(err_buf));
    char masked[64] = {0};
    if (len <= 8) {
        snprintf(masked, sizeof(masked), "****");
    } else {
        snprintf(masked, sizeof(masked), "%.3s...%s", key_buf, key_buf + len - 4);
    }
    explicit_bzero(key_buf, sizeof(key_buf));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "failed to save credentials");
        return 1;
    }
    printf("Logged in for provider '%s' (%s)\n", provider, masked);
    return 0;
}

int
pico_cli_run_logout(int argc, char** argv)
{
    const char* provider = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: pico-agent logout [--provider <id>]\n");
            return 0;
        } else if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) {
            provider = argv[++i];
        } else {
            fprintf(stderr, "Error: unknown logout option '%s'\n", argv[i]);
            return 1;
        }
    }
    char err_buf[256] = {0};
    if (pico_coding_auth_remove(provider, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "logout failed");
        return 1;
    }
    if (provider && provider[0]) {
        printf("Removed credentials for provider '%s'\n", provider);
    } else {
        printf("Logged out (cleared stored credentials)\n");
    }
    return 0;
}
