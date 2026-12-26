#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/session/coding_session_store.h"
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
    (void)pico_cli_store_init();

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

