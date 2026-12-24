#include "cli/app_server/app_server_priv.h"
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
#include "services/ai/coding/worktree/coding_worktree.h"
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
#include <math.h>


int
pico_cli_run_exec(int argc, char** argv)
{
    if (argc > 0 && strcmp(argv[0], "review") == 0) {
        return pico_cli_run_review(argc - 1, argv + 1);
    }
    bool is_exec_resume = false;
    if (argc > 0 && strcmp(argv[0], "resume") == 0) {
        is_exec_resume = true;
        argc--;
        argv++;
    }

    cli_opts_t opts;
    if (is_exec_resume) {
        memset(&opts, 0, sizeof(opts));
        opts.cwd = ".";
        opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
        opts.approval = AI_APPROVAL_ON_REQUEST;
        opts.max_turns = AI_CODING_DEFAULT_MAX_TURNS;
        const char* pos1 = NULL;
        const char* pos2 = NULL;
        for (int i = 0; i < argc; i++) {
            const char* a = argv[i];
            if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
                opts.help = true;
                break;
            } else if (strcmp(a, "--last") == 0 || strcmp(a, "-l") == 0) {
                opts.continue_latest = true;
            } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                       i + 1 < argc) {
                opts.cwd = argv[++i];
            } else if (strcmp(a, "--add-dir") == 0 && i + 1 < argc) {
                if (opts.extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
                    opts.extra_writable_dirs[opts.extra_writable_dir_count++] = argv[++i];
                } else {
                    i++;
                }
            } else if ((strcmp(a, "--sandbox") == 0 || strcmp(a, "-s") == 0) && i + 1 < argc) {
                opts.sandbox = ai_sandbox_mode_from_string(argv[++i]);
                opts.has_sandbox = true;
            } else if ((strcmp(a, "--approval") == 0 || strcmp(a, "--ask-for-approval") == 0 ||
                        strcmp(a, "-a") == 0) &&
                       i + 1 < argc) {
                opts.approval = ai_approval_policy_from_string(argv[++i]);
                opts.has_approval = true;
            } else if (strcmp(a, "--full-auto") == 0) {
                opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                opts.approval = AI_APPROVAL_ON_REQUEST;
                opts.has_sandbox = true;
                opts.has_approval = true;
            } else if (strcmp(a, "--auto") == 0 || strcmp(a, "--yolo") == 0) {
                opts.sandbox = AI_SANDBOX_WORKSPACE_WRITE;
                opts.approval = AI_APPROVAL_NEVER;
                opts.has_sandbox = true;
                opts.has_approval = true;
            } else if (strcmp(a, "--dangerously-bypass-approvals-and-sandbox") == 0) {
                opts.sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;
                opts.approval = AI_APPROVAL_NEVER;
                opts.has_sandbox = true;
                opts.has_approval = true;
            } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
                opts.model = argv[++i];
            } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
                opts.provider = argv[++i];
            } else if (strcmp(a, "--effort") == 0 && i + 1 < argc) {
                opts.reasoning_effort = argv[++i];
            } else if ((strcmp(a, "--profile") == 0 || strcmp(a, "-p") == 0) && i + 1 < argc) {
                opts.profile = argv[++i];
            } else if (strcmp(a, "-c") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
                if (opts.config_override_count < 32) {
                    opts.config_overrides[opts.config_override_count++] = argv[++i];
                } else {
                    i++;
                }
            } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
                opts.config_path = argv[++i];
            } else if ((strcmp(a, "--output-last-message") == 0 || strcmp(a, "-o") == 0) &&
                       i + 1 < argc) {
                opts.output_last_message = argv[++i];
            } else if (strcmp(a, "--output-schema") == 0 && i + 1 < argc) {
                opts.output_schema_path = argv[++i];
            } else if (strcmp(a, "--ephemeral") == 0) {
                opts.ephemeral = true;
            } else if (strcmp(a, "--json") == 0) {
                opts.json_output = true;
            } else if (strcmp(a, "--experimental-json") == 0 || strcmp(a, "--codex-events") == 0) {
                opts.json_output = true;
                opts.codex_events = true;
            } else if (strcmp(a, "--thinking") == 0) {
                opts.enable_thinking = true;
                opts.has_thinking = true;
            } else if (strcmp(a, "--search") == 0 || strcmp(a, "--web-search") == 0) {
                opts.enable_web_search = true;
                opts.has_web_search = true;
            } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
                opts.verbose = true;
            } else if (!pos1) {
                pos1 = a;
            } else if (!pos2) {
                pos2 = a;
            } else {
                fprintf(stderr, "Unknown option: %s\n", a);
                coding_cli_print_exec_usage();
                return 1;
            }
        }
        if (opts.continue_latest) {
            opts.prompt = pos1;
        } else if (pos1 && pos2) {
            opts.resume_id = pos1;
            opts.prompt = pos2;
        } else if (pos1) {
            opts.continue_latest = true;
            opts.prompt = pos1;
        }
    } else if (coding_cli_parse_opts(argc, argv, &opts, true) != 0) {
        coding_cli_print_exec_usage();
        return 1;
    }

    if (opts.help) {
        coding_cli_print_exec_usage();
        return 0;
    }

    char*       stdin_prompt = NULL;
    const char* prompt = opts.prompt;
    if (!prompt || strcmp(prompt, "-") == 0) {
        if (!isatty(STDIN_FILENO) || (prompt && strcmp(prompt, "-") == 0)) {
            stdin_prompt = coding_cli_read_stdin_all();
            prompt = stdin_prompt;
        }
    }
    if (!prompt || !prompt[0]) {
        fprintf(stderr, "Error: prompt is required for `pico-agent exec`\n");
        free(stdin_prompt);
        coding_cli_print_exec_usage();
        return 1;
    }

    char ws_real[PATH_MAX];
    if (!realpath(opts.cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", opts.cwd);
        free(stdin_prompt);
        return 1;
    }

    char wt_base_repo[PATH_MAX] = {0};
    char wt_name[128] = {0};
    if (opts.use_worktree) {
        coding_worktree_info_t wti;
        char                   wterr[256] = {0};
        if (coding_worktree_create(ws_real, opts.worktree_name, opts.worktree_base, &wti, wterr, sizeof(wterr)) != 0) {
            fprintf(stderr, "Error: failed to create worktree: %s\n", wterr[0] ? wterr : "unknown");
            free(stdin_prompt);
            return 1;
        }
        snprintf(wt_base_repo, sizeof(wt_base_repo), "%s", wti.base_repo);
        snprintf(wt_name, sizeof(wt_name), "%s", wti.name);
        snprintf(ws_real, sizeof(ws_real), "%s", wti.path);
        if (!opts.json_output) {
            fprintf(stderr, "[worktree] %s (%s) -> %s\n", wti.name, wti.branch, wti.path);
        }
    }

    char*         schema_wrapped_prompt = NULL;
    csilk_json_t* parsed_output_schema = NULL;
    if (opts.output_schema_path && opts.output_schema_path[0]) {
        char* schema_text = coding_cli_read_file_text_simple(opts.output_schema_path);
        if (!schema_text) {
            fprintf(stderr, "Error: cannot read --output-schema file: %s\n", opts.output_schema_path);
            free(stdin_prompt);
            return 1;
        }
        parsed_output_schema = csilk_json_parse(schema_text);
        if (!parsed_output_schema) {
            fprintf(stderr, "Error: invalid JSON in --output-schema file: %s\n", opts.output_schema_path);
            free(schema_text);
            free(stdin_prompt);
            return 1;
        }
        size_t slen = strlen(prompt) + strlen(schema_text) + 256;
        schema_wrapped_prompt = (char*)malloc(slen);
        if (schema_wrapped_prompt) {
            snprintf(schema_wrapped_prompt,
                     slen,
                     "%s\n\n[OUTPUT SCHEMA REQUIREMENT]\n"
                     "Respond with ONLY valid JSON matching the following JSON Schema (no extra prose):\n%s\n",
                     prompt,
                     schema_text);
            prompt = schema_wrapped_prompt;
        }
        free(schema_text);
    }

    if (opts.remote_url && opts.remote_url[0]) {
        int rrc = pico_remote_run_exec(opts.remote_url,
                                       opts.remote_auth_token_env,
                                       opts.model,
                                       prompt,
                                       opts.json_output,
                                       opts.output_last_message);
        csilk_json_free(parsed_output_schema);
        free(schema_wrapped_prompt);
        free(stdin_prompt);
        return rrc;
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts.config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        csilk_json_free(parsed_output_schema);
        free(schema_wrapped_prompt);
        free(stdin_prompt);
        return 1;
    }

    pico_coding_config_t cfg;
    if (coding_cli_apply_layered_config(ws_real, &opts, &cfg) != 0) {
        csilk_json_free(parsed_output_schema);
        free(schema_wrapped_prompt);
        free(stdin_prompt);
        pico_local_runtime_shutdown();
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = coding_cli_sigint_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    csilk_json_t* history = csilk_json_array();
    char          session_id[64] = {0};
    pico_cli_session_generate_id(session_id, sizeof(session_id));
    int    total_tokens = 0;
    double total_cost = 0.0;

    if (opts.resume_id || opts.continue_latest) {
        char target_id[64] = {0};
        if (opts.resume_id) {
            snprintf(target_id, sizeof(target_id), "%s", opts.resume_id);
        } else if (pico_cli_session_find_latest(ws_real, target_id, sizeof(target_id)) != 0) {
            target_id[0] = '\0';
        }
        if (target_id[0]) {
            pico_cli_session_meta_t loaded;
            csilk_json_t*           lhist = NULL;
            if (pico_cli_session_load(target_id, &loaded, &lhist) == 0 && lhist) {
                csilk_json_free(history);
                history = lhist;
                snprintf(session_id, sizeof(session_id), "%s", loaded.id);
                total_tokens = loaded.total_tokens;
                total_cost = loaded.total_cost;
            } else {
                fprintf(stderr, "Error: session not found: %s\n", target_id);
                csilk_json_free(history);
                ai_approval_session_cache_free(&cache);
                pico_local_runtime_shutdown();
                csilk_json_free(parsed_output_schema);
                free(schema_wrapped_prompt);
                free(stdin_prompt);
                return 1;
            }
        } else if (is_exec_resume) {
            fprintf(stderr, "Error: no previous session found for workspace %s\n", ws_real);
            csilk_json_free(history);
            ai_approval_session_cache_free(&cache);
            pico_local_runtime_shutdown();
            csilk_json_free(parsed_output_schema);
            free(schema_wrapped_prompt);
            free(stdin_prompt);
            return 1;
        }
    }

    g_cli_codex_events = opts.codex_events;
    g_cli_verbose = opts.verbose;
    snprintf(g_cli_thread_id, sizeof(g_cli_thread_id), "%s", session_id);

    bool               has_tty = (access("/dev/tty", R_OK | W_OK) == 0);
    ai_runtime_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    char* session_hook_ctx = NULL;
    char* prompt_hook_ctx = NULL;
    char* effective_prompt = NULL;
    const char* turn_prompt = prompt;
    coding_hooks_run_session_start(
        ws_real, session_id, is_exec_resume ? "resume" : "exec", &session_hook_ctx);
    {
        char ups_block[512] = {0};
        if (!coding_hooks_run_user_prompt_submit(
                ws_real, session_id, prompt, &prompt_hook_ctx, ups_block, sizeof(ups_block))) {
            fprintf(stderr,
                    "Error: prompt blocked by UserPromptSubmit hook: %s\n",
                    ups_block[0] ? ups_block : "blocked");
            free(session_hook_ctx);
            free(prompt_hook_ctx);
            csilk_json_free(history);
            ai_approval_session_cache_free(&cache);
            pico_local_runtime_shutdown();
            csilk_json_free(parsed_output_schema);
            free(schema_wrapped_prompt);
            free(stdin_prompt);
            return 2;
        }
    }
    if ((session_hook_ctx && session_hook_ctx[0]) || (prompt_hook_ctx && prompt_hook_ctx[0])) {
        static const char k_ss_hdr[] = "\n\n[SESSION HOOK CONTEXT]\n";
        static const char k_pr_hdr[] = "\n\n[PROMPT HOOK CONTEXT]\n";
        size_t need = strlen(prompt) +
                      ((session_hook_ctx && session_hook_ctx[0])
                           ? sizeof(k_ss_hdr) - 1 + strlen(session_hook_ctx)
                           : 0) +
                      ((prompt_hook_ctx && prompt_hook_ctx[0])
                           ? sizeof(k_pr_hdr) - 1 + strlen(prompt_hook_ctx)
                           : 0) +
                      1;
        effective_prompt = (char*)malloc(need);
        if (effective_prompt) {
            size_t pos = 0;
            int    w = snprintf(effective_prompt + pos, need - pos, "%s", prompt);
            if (w > 0) {
                pos += ((size_t)w < need - pos) ? (size_t)w : (need - pos - 1);
            }
            if (session_hook_ctx && session_hook_ctx[0] && pos + 1 < need) {
                w = snprintf(effective_prompt + pos, need - pos, "%s%s", k_ss_hdr, session_hook_ctx);
                if (w > 0) {
                    pos += ((size_t)w < need - pos) ? (size_t)w : (need - pos - 1);
                }
            }
            if (prompt_hook_ctx && prompt_hook_ctx[0] && pos + 1 < need) {
                w = snprintf(effective_prompt + pos, need - pos, "%s%s", k_pr_hdr, prompt_hook_ctx);
                if (w > 0) {
                    pos += ((size_t)w < need - pos) ? (size_t)w : (need - pos - 1);
                }
            }
            turn_prompt = effective_prompt;
        }
    }
    free(session_hook_ctx);
    free(prompt_hook_ctx);
    char* last_msg = NULL;
    int   rc = coding_cli_run_single_turn(ws_real,
                               opts.extra_writable_dirs,
                               opts.extra_writable_dir_count,
                               opts.sandbox,
                               opts.approval,
                               opts.provider,
                               opts.model,
                               opts.reasoning_effort,
                               opts.max_turns,
                               &cfg,
                               opts.enable_thinking,
                               opts.enable_web_search,
                               opts.image_paths,
                               opts.image_count,
                               opts.json_output,
                               &cache,
                               NULL,
                               &history,
                               turn_prompt,
                               has_tty && !opts.json_output,
                               &stats,
                               &last_msg);
    free(effective_prompt);

    coding_hooks_run_stop(ws_real,
                          session_id,
                          rc == 0 ? "ok" : "error",
                          stats.total_tokens,
                          last_msg ? last_msg : "");
    coding_hooks_run_notification(ws_real,
                                  session_id,
                                  rc == 0 ? "turn_complete" : "turn_error",
                                  "exec",
                                  rc == 0 ? "Execution completed" : "Execution failed");
    if (cfg.notify_cmd[0]) {
        pico_cli_fire_notify(cfg.notify_cmd,
                             session_id,
                             ws_real,
                             rc == 0 ? "ok" : "error",
                             stats.total_tokens,
                             last_msg ? last_msg : "",
                             true);
    }

    bool is_git_repo = false;
    {
        char gdir[PATH_MAX];
        snprintf(gdir, sizeof(gdir), "%s", ws_real);
        for (int depth = 0; depth < 32; depth++) {
            char gp[PATH_MAX + 16];
            if (snprintf(gp, sizeof(gp), "%s/.git", gdir) < (int)sizeof(gp) &&
                access(gp, F_OK) == 0) {
                is_git_repo = true;
                break;
            }
            char* sl = strrchr(gdir, '/');
            if (!sl || sl == gdir) {
                break;
            }
            *sl = '\0';
        }
    }
    (void)opts.color_mode;
    if (!is_git_repo && !opts.skip_git_repo_check && !opts.json_output) {
        fprintf(stderr, "[note] workspace is not a git repository (use --skip-git-repo-check to silence)\n");
        fflush(stderr);
    }
    if (wt_name[0] && wt_base_repo[0] && !opts.json_output) {
        fprintf(stderr,
                "[worktree] %s (%s) — manage via: pico-agent worktree diff/apply/merge/clean -C %s %s\n",
                wt_name,
                ws_real,
                wt_base_repo,
                wt_name);
        fflush(stderr);
    }

    if (opts.output_last_message && opts.output_last_message[0] && last_msg) {
        if (coding_cli_write_output_file_atomic(opts.output_last_message, last_msg) != 0) {
            fprintf(stderr, "Error: failed to write --output-last-message: %s\n", opts.output_last_message);
            rc = 1;
        }
    }
    if (rc == 0 && parsed_output_schema) {
        char verr[256] = {0};
        if (!pico_cli_validate_json_schema(last_msg, parsed_output_schema, verr, sizeof(verr))) {
            /* Automatic single repair turn matching Codex --output-schema UX */
            char repair_prompt[1024];
            snprintf(repair_prompt,
                     sizeof(repair_prompt),
                     "Your previous response failed JSON Schema validation: %s\n"
                     "Respond again with ONLY valid JSON matching the required schema (no extra prose).",
                     verr[0] ? verr : "schema mismatch");
            char*              repaired = NULL;
            ai_runtime_stats_t rstats;
            memset(&rstats, 0, sizeof(rstats));
            int rrc = coding_cli_run_single_turn(ws_real,
                                      opts.extra_writable_dirs,
                                      opts.extra_writable_dir_count,
                                      opts.sandbox,
                                      opts.approval,
                                      opts.provider,
                                      opts.model,
                                      opts.reasoning_effort,
                                      opts.max_turns,
                                      NULL,
                                      opts.enable_thinking,
                                      opts.enable_web_search,
                                      NULL,
                                      0,
                                      opts.json_output,
                                      &cache,
                                      NULL,
                                      &history,
                                      repair_prompt,
                                      false,
                                      &rstats,
                                      &repaired);
            stats.total_tokens += rstats.total_tokens;
            stats.prompt_tokens += rstats.prompt_tokens;
            stats.completion_tokens += rstats.completion_tokens;
            stats.total_cost += rstats.total_cost;
            if (rrc == 0 && repaired && repaired[0]) {
                free(last_msg);
                last_msg = repaired;
                repaired = NULL;
                if (opts.output_last_message && opts.output_last_message[0]) {
                    (void)coding_cli_write_output_file_atomic(opts.output_last_message, last_msg);
                }
            }
            free(repaired);
            verr[0] = '\0';
            if (rrc != 0 ||
                !pico_cli_validate_json_schema(last_msg, parsed_output_schema, verr, sizeof(verr))) {
                fprintf(stderr,
                        "Error: final output failed --output-schema validation: %s\n",
                        verr[0] ? verr : "schema mismatch");
                rc = 1;
            }
        }
    }

    if (!opts.ephemeral && csilk_json_array_size(history) > 0) {
        total_tokens += stats.total_tokens;
        total_cost += stats.total_cost;
        coding_cli_plain_save_session(session_id,
                           ws_real,
                           opts.provider,
                           opts.model,
                           opts.sandbox,
                           opts.approval,
                           total_tokens,
                           total_cost,
                           history);
    }

    coding_hooks_run_session_end(ws_real, session_id, rc == 0 ? "exit" : "error");
    g_cli_codex_events = false;
    g_cli_verbose = false;
    g_cli_thread_id[0] = '\0';
    csilk_json_free(parsed_output_schema);
    free(last_msg);
    csilk_json_free(history);
    ai_approval_session_cache_free(&cache);
    pico_local_runtime_shutdown();
    free(schema_wrapped_prompt);
    free(stdin_prompt);
    return rc;
}

