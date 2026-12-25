#include "cli/exec/coding_cli_exec_run_priv.h"

#include "services/ai/coding/hooks/coding_hooks.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
coding_cli_exec_run_priv_parse_resume_opts(int argc, char** argv, cli_opts_t* opts)
{
    memset(opts, 0, sizeof(*opts));
    opts->cwd = ".";
    opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
    opts->approval = AI_APPROVAL_ON_REQUEST;
    opts->max_turns = AI_CODING_DEFAULT_MAX_TURNS;
    const char* pos1 = NULL;
    const char* pos2 = NULL;
    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            opts->help = true;
            break;
        } else if (strcmp(a, "--last") == 0 || strcmp(a, "-l") == 0) {
            opts->continue_latest = true;
        } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                   i + 1 < argc) {
            opts->cwd = argv[++i];
        } else if (strcmp(a, "--add-dir") == 0 && i + 1 < argc) {
            if (opts->extra_writable_dir_count < AI_MAX_EXTRA_WRITABLE_DIRS) {
                opts->extra_writable_dirs[opts->extra_writable_dir_count++] = argv[++i];
            } else {
                i++;
            }
        } else if ((strcmp(a, "--sandbox") == 0 || strcmp(a, "-s") == 0) && i + 1 < argc) {
            opts->sandbox = ai_sandbox_mode_from_string(argv[++i]);
            opts->has_sandbox = true;
        } else if ((strcmp(a, "--approval") == 0 || strcmp(a, "--ask-for-approval") == 0 ||
                    strcmp(a, "-a") == 0) &&
                   i + 1 < argc) {
            opts->approval = ai_approval_policy_from_string(argv[++i]);
            opts->has_approval = true;
        } else if (strcmp(a, "--full-auto") == 0) {
            opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts->approval = AI_APPROVAL_ON_REQUEST;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--auto") == 0 || strcmp(a, "--yolo") == 0) {
            opts->sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if (strcmp(a, "--dangerously-bypass-approvals-and-sandbox") == 0) {
            opts->sandbox = AI_SANDBOX_DANGER_FULL_ACCESS;
            opts->approval = AI_APPROVAL_NEVER;
            opts->has_sandbox = true;
            opts->has_approval = true;
        } else if ((strcmp(a, "--model") == 0 || strcmp(a, "-m") == 0) && i + 1 < argc) {
            opts->model = argv[++i];
        } else if (strcmp(a, "--provider") == 0 && i + 1 < argc) {
            opts->provider = argv[++i];
        } else if (strcmp(a, "--effort") == 0 && i + 1 < argc) {
            opts->reasoning_effort = argv[++i];
        } else if ((strcmp(a, "--profile") == 0 || strcmp(a, "-p") == 0) && i + 1 < argc) {
            opts->profile = argv[++i];
        } else if (strcmp(a, "-c") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
            if (opts->config_override_count < 32) {
                opts->config_overrides[opts->config_override_count++] = argv[++i];
            } else {
                i++;
            }
        } else if (strcmp(a, "--config") == 0 && i + 1 < argc) {
            opts->config_path = argv[++i];
        } else if ((strcmp(a, "--output-last-message") == 0 || strcmp(a, "-o") == 0) &&
                   i + 1 < argc) {
            opts->output_last_message = argv[++i];
        } else if (strcmp(a, "--output-schema") == 0 && i + 1 < argc) {
            opts->output_schema_path = argv[++i];
        } else if (strcmp(a, "--ephemeral") == 0) {
            opts->ephemeral = true;
        } else if (strcmp(a, "--json") == 0) {
            opts->json_output = true;
        } else if (strcmp(a, "--experimental-json") == 0 || strcmp(a, "--codex-events") == 0) {
            opts->json_output = true;
            opts->codex_events = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts->enable_thinking = true;
            opts->has_thinking = true;
        } else if (strcmp(a, "--search") == 0 || strcmp(a, "--web-search") == 0) {
            opts->enable_web_search = true;
            opts->has_web_search = true;
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            opts->verbose = true;
        } else if (!pos1) {
            pos1 = a;
        } else if (!pos2) {
            pos2 = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            coding_cli_print_exec_usage();
            return -1;
        }
    }
    if (opts->continue_latest) {
        opts->prompt = pos1;
    } else if (pos1 && pos2) {
        opts->resume_id = pos1;
        opts->prompt = pos2;
    } else if (pos1) {
        opts->continue_latest = true;
        opts->prompt = pos1;
    }
    return 0;
}

int
coding_cli_exec_run_priv_load_output_schema(const char*    schema_path,
                                            const char*    prompt,
                                            csilk_json_t** out_schema,
                                            char**         out_wrapped_prompt)
{
    *out_schema = NULL;
    *out_wrapped_prompt = NULL;
    char* schema_text = coding_cli_read_file_text_simple(schema_path);
    if (!schema_text) {
        fprintf(stderr, "Error: cannot read --output-schema file: %s\n", schema_path);
        return -1;
    }
    csilk_json_t* parsed = csilk_json_parse(schema_text);
    if (!parsed) {
        fprintf(stderr, "Error: invalid JSON in --output-schema file: %s\n", schema_path);
        free(schema_text);
        return -1;
    }
    size_t slen = strlen(prompt) + strlen(schema_text) + 256;
    char*  wrapped = (char*)malloc(slen);
    if (wrapped) {
        snprintf(wrapped,
                 slen,
                 "%s\n\n[OUTPUT SCHEMA REQUIREMENT]\n"
                 "Respond with ONLY valid JSON matching the following JSON Schema (no extra prose):\n%s\n",
                 prompt,
                 schema_text);
    }
    free(schema_text);
    *out_schema = parsed;
    *out_wrapped_prompt = wrapped;
    return 0;
}

int
coding_cli_exec_run_priv_prepare_hooks_prompt(const char* ws_real,
                                              const char* session_id,
                                              bool        is_exec_resume,
                                              const char* prompt,
                                              char**      out_effective_prompt)
{
    *out_effective_prompt = NULL;
    char* session_hook_ctx = NULL;
    char* prompt_hook_ctx = NULL;
    coding_hooks_run_session_start(
        ws_real, session_id, is_exec_resume ? "resume" : "exec", &session_hook_ctx);
    char ups_block[512] = {0};
    if (!coding_hooks_run_user_prompt_submit(
            ws_real, session_id, prompt, &prompt_hook_ctx, ups_block, sizeof(ups_block))) {
        fprintf(stderr,
                "Error: prompt blocked by UserPromptSubmit hook: %s\n",
                ups_block[0] ? ups_block : "blocked");
        free(session_hook_ctx);
        free(prompt_hook_ctx);
        return 2;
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
        char* effective_prompt = (char*)malloc(need);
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
            *out_effective_prompt = effective_prompt;
        }
    }
    free(session_hook_ctx);
    free(prompt_hook_ctx);
    return 0;
}

bool
coding_cli_exec_run_priv_is_git_repo(const char* ws_real)
{
    char gdir[PATH_MAX];
    snprintf(gdir, sizeof(gdir), "%s", ws_real);
    for (int depth = 0; depth < 32; depth++) {
        char gp[PATH_MAX + 16];
        if (snprintf(gp, sizeof(gp), "%s/.git", gdir) < (int)sizeof(gp) &&
            access(gp, F_OK) == 0) {
            return true;
        }
        char* sl = strrchr(gdir, '/');
        if (!sl || sl == gdir) {
            break;
        }
        *sl = '\0';
    }
    return false;
}

int
coding_cli_exec_run_priv_repair_output_schema(const char*                  ws_real,
                                              const cli_opts_t*            opts,
                                              ai_approval_session_cache_t* cache,
                                              csilk_json_t**               history_ptr,
                                              const csilk_json_t*          parsed_output_schema,
                                              ai_runtime_stats_t*          stats,
                                              char**                       last_msg_ptr)
{
    char verr[256] = {0};
    if (pico_cli_validate_json_schema(*last_msg_ptr, parsed_output_schema, verr, sizeof(verr))) {
        return 0;
    }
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
                                         opts->extra_writable_dirs,
                                         opts->extra_writable_dir_count,
                                         opts->sandbox,
                                         opts->approval,
                                         opts->provider,
                                         opts->model,
                                         opts->reasoning_effort,
                                         opts->max_turns,
                                         NULL,
                                         opts->enable_thinking,
                                         opts->enable_web_search,
                                         NULL,
                                         0,
                                         opts->json_output,
                                         cache,
                                         NULL,
                                         history_ptr,
                                         repair_prompt,
                                         false,
                                         &rstats,
                                         &repaired);
    stats->total_tokens += rstats.total_tokens;
    stats->prompt_tokens += rstats.prompt_tokens;
    stats->completion_tokens += rstats.completion_tokens;
    stats->total_cost += rstats.total_cost;
    if (rrc == 0 && repaired && repaired[0]) {
        free(*last_msg_ptr);
        *last_msg_ptr = repaired;
        repaired = NULL;
        if (opts->output_last_message && opts->output_last_message[0]) {
            (void)coding_cli_write_output_file_atomic(opts->output_last_message, *last_msg_ptr);
        }
    }
    free(repaired);
    verr[0] = '\0';
    if (rrc != 0 ||
        !pico_cli_validate_json_schema(*last_msg_ptr, parsed_output_schema, verr, sizeof(verr))) {
        fprintf(stderr,
                "Error: final output failed --output-schema validation: %s\n",
                verr[0] ? verr : "schema mismatch");
        return -1;
    }
    return 0;
}
