/* coding_cli_review.c — pico_cli_run_review.
 * Split out of coding_cli_exec.c. */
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
#include "services/ai/coding/review/coding_review_findings.h"
#include "services/ai/coding/review/coding_review_impact_plan.h"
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
pico_cli_run_review(int argc, char** argv)
{
    cli_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.cwd = ".";
    opts.sandbox = AI_SANDBOX_READ_ONLY;
    opts.approval = AI_APPROVAL_ON_REQUEST;
    opts.has_sandbox = true;
    opts.has_approval = true;
    opts.max_turns = AI_CODING_DEFAULT_MAX_TURNS;

    const char* base_ref = NULL;
    const char* commit_sha = NULL;
    const char* review_title = NULL;
    bool        uncommitted = false;
    const char* custom_note = NULL;

    for (int i = 0; i < argc; i++) {
        const char* a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            printf("Usage: pico-agent review [--uncommitted | --base <ref> | --commit <sha>] [options] [instructions]\n"
                   "Options:\n"
                   "  --uncommitted          Review staged, unstaged, and untracked changes (default)\n"
                   "  --base <ref>           Review changes against a base branch/ref\n"
                   "  --commit <sha>         Review changes introduced by a single commit\n"
                   "  --title <title>        Optional review title header\n"
                   "  -C, --cd, --cwd <dir>  Workspace directory (default: .)\n"
                   "  -m, --model <name>     Override model name\n"
                   "  --provider <id>        Override provider id\n"
                   "  --effort <level>       Reasoning effort: auto | low | medium | high\n"
                   "  -p, --profile <name>   Load named profile from config.json\n"
                   "  -c <key=value>         Override config setting (repeatable)\n"
                   "  --config <path>        Path to ai.json config file\n"
                   "  -o, --output-last-message <file>\n"
                   "                         Write final review report to file\n"
                   "  --thinking             Enable reasoning/thinking output\n"
                   "  --json                 Emit NDJSON events on stdout\n"
                   "  --max-turns <n>        Max tool-use iterations per segment (default: %d; use -c auto_continue=true to continue across segments)\n",
                   AI_CODING_DEFAULT_MAX_TURNS);
            return 0;
        } else if (strcmp(a, "--base") == 0 && i + 1 < argc) {
            base_ref = argv[++i];
        } else if (strcmp(a, "--commit") == 0 && i + 1 < argc) {
            commit_sha = argv[++i];
        } else if (strcmp(a, "--title") == 0 && i + 1 < argc) {
            review_title = argv[++i];
        } else if (strcmp(a, "--uncommitted") == 0) {
            uncommitted = true;
        } else if ((strcmp(a, "--cwd") == 0 || strcmp(a, "--cd") == 0 || strcmp(a, "-C") == 0) &&
                   i + 1 < argc) {
            opts.cwd = argv[++i];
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
        } else if (strcmp(a, "--max-turns") == 0 && i + 1 < argc) {
            int mt = atoi(argv[++i]);
            if (mt > 0 && mt <= AI_CODING_MAX_TURNS_LIMIT) {
                opts.max_turns = mt;
                opts.has_max_turns = true;
            }
        } else if (strcmp(a, "--json") == 0) {
            opts.json_output = true;
        } else if (strcmp(a, "--thinking") == 0) {
            opts.enable_thinking = true;
            opts.has_thinking = true;
        } else if (strcmp(a, "--search") == 0 || strcmp(a, "--web-search") == 0) {
            opts.enable_web_search = true;
            opts.has_web_search = true;
        } else if (!custom_note && a[0] != '-') {
            custom_note = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            return 1;
        }
    }
    int mode_flags = (uncommitted ? 1 : 0) + ((base_ref && base_ref[0]) ? 1 : 0) +
                     ((commit_sha && commit_sha[0]) ? 1 : 0);
    if (mode_flags > 1) {
        fprintf(stderr, "Error: --uncommitted, --base, and --commit are mutually exclusive\n");
        return 1;
    }

    char ws_real[PATH_MAX];
    if (!realpath(opts.cwd, ws_real)) {
        fprintf(stderr, "Error: workspace directory does not exist: %s\n", opts.cwd);
        return 1;
    }

    char err_buf[256] = {0};
    if (pico_local_runtime_init(opts.config_path, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: %s\n", err_buf[0] ? err_buf : "local runtime init failed");
        return 1;
    }

    pico_coding_config_t cfg;
    if (coding_cli_apply_layered_config(ws_real, &opts, &cfg) != 0) {
        pico_local_runtime_shutdown();
        return 1;
    }
    /* Force read-only sandbox for code review */
    opts.sandbox = AI_SANDBOX_READ_ONLY;

    char git_cmd[PATH_MAX * 2 + 256];
    char escaped[PATH_MAX];
    if (commit_sha && commit_sha[0]) {
        if (!coding_cli_shell_escape_single_quoted(commit_sha, escaped, sizeof(escaped))) {
            pico_local_runtime_shutdown();
            return 1;
        }
        snprintf(git_cmd, sizeof(git_cmd), "git show --stat --patch %s", escaped);
    } else if (base_ref && base_ref[0]) {
        if (!coding_cli_shell_escape_single_quoted(base_ref, escaped, sizeof(escaped))) {
            pico_local_runtime_shutdown();
            return 1;
        }
        snprintf(git_cmd, sizeof(git_cmd), "git diff --stat %s...HEAD && git diff %s...HEAD", escaped, escaped);
    } else {
        snprintf(git_cmd,
                 sizeof(git_cmd),
                 "git status --short && git diff HEAD; "
                 "un=$(git ls-files --others --exclude-standard | head -n 20); "
                 "if [ -n \"$un\" ]; then "
                 "printf '\\n=== UNTRACKED FILES (preview) ===\\n'; "
                 "for f in $un; do "
                 "printf '\\n--- untracked: %%s ---\\n' \"$f\"; "
                 "head -c 1024 \"$f\" 2>/dev/null || true; "
                 "done | head -c 12288; "
                 "fi");
    }

    coding_shell_result_t sres;
    coding_shell_run(ws_real, NULL, git_cmd, AI_SANDBOX_READ_ONLY, false, 8000, NULL, NULL, NULL, &sres);
    const char* diff_text = (sres.stdout_buf && sres.stdout_buf[0]) ? sres.stdout_buf : "(empty diff)";
    char*       prompt = coding_review_build_prompt(diff_text, review_title, custom_note, 48000);
    coding_shell_result_free(&sres);
    if (!prompt) {
        pico_local_runtime_shutdown();
        return 1;
    }

    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    csilk_json_t* history = csilk_json_array();
    char*         last_msg = NULL;
    g_cli_verbose = opts.verbose;
    coding_review_findings_clear();
    int           rc = coding_cli_run_single_turn(ws_real,
                                       NULL,
                                       0,
                                       AI_SANDBOX_READ_ONLY,
                                       AI_APPROVAL_ON_REQUEST,
                                       opts.provider,
                                       opts.model,
                                       opts.reasoning_effort,
                                       opts.max_turns,
                                       &cfg,
                                       opts.enable_thinking,
                                       opts.enable_web_search,
                                       NULL,
                                       0,
                                       opts.json_output,
                                       &cache,
                                       NULL,
                                       &history,
                                       prompt,
                                       false,
                                       NULL,
                                       &last_msg);
    if (coding_review_findings_count() > 0) {
        char* findings_md = coding_review_findings_format_markdown();
        if (findings_md && findings_md[0]) {
            const char* base = last_msg ? last_msg : "";
            size_t      blen = strlen(base);
            size_t      flen = strlen(findings_md);
            char*       merged = (char*)malloc(blen + flen + 3);
            if (merged) {
                memcpy(merged, base, blen);
                if (blen > 0) {
                    merged[blen++] = '\n';
                    merged[blen++] = '\n';
                }
                memcpy(merged + blen, findings_md, flen + 1);
                free(last_msg);
                last_msg = merged;
            }
        }
        free(findings_md);
    }
    coding_review_findings_clear();
    if (opts.output_last_message && opts.output_last_message[0] && last_msg) {
        if (coding_cli_write_output_file_atomic(opts.output_last_message, last_msg) != 0) {
            fprintf(stderr, "Error: failed to write --output-last-message: %s\n", opts.output_last_message);
            rc = 1;
        }
    }
    coding_hooks_run_stop(ws_real,
                          "",
                          rc == 0 ? "ok" : "error",
                          0,
                          last_msg ? last_msg : "");
    coding_hooks_run_notification(ws_real,
                                  "",
                                  rc == 0 ? "turn_complete" : "turn_error",
                                  "review",
                                  rc == 0 ? "Review completed" : "Review failed");
    coding_hooks_run_session_end(ws_real, "", rc == 0 ? "exit" : "error");
    if (cfg.notify_cmd[0]) {
        pico_cli_fire_notify(cfg.notify_cmd,
                             "",
                             ws_real,
                             rc == 0 ? "ok" : "error",
                             0,
                             last_msg ? last_msg : "",
                             true);
    }
    free(last_msg);
    free(prompt);
    csilk_json_free(history);
    ai_approval_session_cache_free(&cache);
    pico_local_runtime_shutdown();
    return rc;
}
