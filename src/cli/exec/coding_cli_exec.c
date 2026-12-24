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

static bool
json_type_matches(const csilk_json_t* val, const char* type_name)
{
    if (!val || !type_name) {
        return false;
    }
    if (strcmp(type_name, "object") == 0) {
        return csilk_json_is_object(val);
    }
    if (strcmp(type_name, "array") == 0) {
        return csilk_json_is_array(val);
    }
    if (strcmp(type_name, "string") == 0) {
        return csilk_json_is_string(val);
    }
    if (strcmp(type_name, "number") == 0) {
        return csilk_json_is_number(val);
    }
    if (strcmp(type_name, "integer") == 0) {
        if (!csilk_json_is_number(val)) {
            return false;
        }
        double d = csilk_json_number_value(val);
        return isfinite(d) && floor(d) == d;
    }
    if (strcmp(type_name, "boolean") == 0) {
        return csilk_json_is_bool(val);
    }
    if (strcmp(type_name, "null") == 0) {
        return csilk_json_is_null(val);
    }
    return true;
}

static bool
validate_json_node(const csilk_json_t* val,
                   const csilk_json_t* schema,
                   const char*         path,
                   int                 depth,
                   char*               err_buf,
                   size_t              err_cap)
{
    if (!schema || !csilk_json_is_object(schema)) {
        return true;
    }
    if (depth > 32) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s: schema nesting depth exceeded", path);
        }
        return false;
    }

    const csilk_json_t* type_node = csilk_json_get(schema, "type");
    if (type_node) {
        bool ok = false;
        if (csilk_json_is_string(type_node)) {
            ok = json_type_matches(val, csilk_json_string_value(type_node));
        } else if (csilk_json_is_array(type_node)) {
            size_t tn = csilk_json_array_size(type_node);
            for (size_t i = 0; i < tn; i++) {
                const char* t = csilk_json_string_value(csilk_json_array_get(type_node, i));
                if (t && json_type_matches(val, t)) {
                    ok = true;
                    break;
                }
            }
        }
        if (!ok) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: value does not match expected type", path);
            }
            return false;
        }
    }

    const csilk_json_t* enum_node = csilk_json_get_array(schema, "enum");
    if (enum_node && csilk_json_is_array(enum_node)) {
        char*  vser = csilk_json_serialize(val, NULL);
        bool   matched = false;
        size_t en = csilk_json_array_size(enum_node);
        for (size_t i = 0; i < en; i++) {
            const csilk_json_t* cand = csilk_json_array_get(enum_node, i);
            char*               cser = cand ? csilk_json_serialize(cand, NULL) : NULL;
            if (vser && cser && strcmp(vser, cser) == 0) {
                matched = true;
                free(cser);
                break;
            }
            free(cser);
        }
        free(vser);
        if (!matched) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: value is not in enum", path);
            }
            return false;
        }
    }

    if (csilk_json_is_string(val)) {
        const char*         s = csilk_json_string_value(val);
        size_t              slen = s ? strlen(s) : 0;
        const csilk_json_t* minl = csilk_json_get(schema, "minLength");
        const csilk_json_t* maxl = csilk_json_get(schema, "maxLength");
        if (minl && csilk_json_is_number(minl) && (double)slen < csilk_json_number_value(minl)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: string shorter than minLength", path);
            }
            return false;
        }
        if (maxl && csilk_json_is_number(maxl) && (double)slen > csilk_json_number_value(maxl)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: string longer than maxLength", path);
            }
            return false;
        }
    }

    if (csilk_json_is_number(val)) {
        double              d = csilk_json_number_value(val);
        const csilk_json_t* minv = csilk_json_get(schema, "minimum");
        const csilk_json_t* maxv = csilk_json_get(schema, "maximum");
        if (minv && csilk_json_is_number(minv) && d < csilk_json_number_value(minv)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: number less than minimum", path);
            }
            return false;
        }
        if (maxv && csilk_json_is_number(maxv) && d > csilk_json_number_value(maxv)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: number greater than maximum", path);
            }
            return false;
        }
    }

    if (csilk_json_is_array(val)) {
        size_t              an = csilk_json_array_size(val);
        const csilk_json_t* mini = csilk_json_get(schema, "minItems");
        const csilk_json_t* maxi = csilk_json_get(schema, "maxItems");
        if (mini && csilk_json_is_number(mini) && (double)an < csilk_json_number_value(mini)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: array has fewer items than minItems", path);
            }
            return false;
        }
        if (maxi && csilk_json_is_number(maxi) && (double)an > csilk_json_number_value(maxi)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: array has more items than maxItems", path);
            }
            return false;
        }
        const csilk_json_t* item_schema = csilk_json_get_object(schema, "items");
        if (item_schema) {
            for (size_t i = 0; i < an; i++) {
                char child_path[256];
                snprintf(child_path, sizeof(child_path), "%s[%zu]", path, i);
                if (!validate_json_node(csilk_json_array_get(val, i),
                                        item_schema,
                                        child_path,
                                        depth + 1,
                                        err_buf,
                                        err_cap)) {
                    return false;
                }
            }
        }
    }

    if (csilk_json_is_object(val)) {
        const csilk_json_t* req = csilk_json_get_array(schema, "required");
        if (req && csilk_json_is_array(req)) {
            size_t rn = csilk_json_array_size(req);
            for (size_t i = 0; i < rn; i++) {
                const char* rkey = csilk_json_string_value(csilk_json_array_get(req, i));
                if (rkey && rkey[0] && csilk_json_get(val, rkey) == NULL) {
                    if (err_buf && err_cap > 0) {
                        snprintf(err_buf, err_cap, "%s: missing required property '%s'", path, rkey);
                    }
                    return false;
                }
            }
        }
        const csilk_json_t* props = csilk_json_get_object(schema, "properties");
        const csilk_json_t* add_prop = csilk_json_get(schema, "additionalProperties");
        bool                forbid_extra = (add_prop && csilk_json_is_bool(add_prop) &&
                                            !csilk_json_bool_value(add_prop));
        size_t              vn = csilk_json_object_size(val);
        for (size_t i = 0; i < vn; i++) {
            const char*         k = csilk_json_object_key(val, i);
            const csilk_json_t* v = csilk_json_object_val(val, i);
            if (!k) {
                continue;
            }
            const csilk_json_t* sub_schema = props ? csilk_json_get_object(props, k) : NULL;
            if (!sub_schema) {
                if (forbid_extra) {
                    if (err_buf && err_cap > 0) {
                        snprintf(err_buf, err_cap, "%s: unexpected property '%s'", path, k);
                    }
                    return false;
                }
                continue;
            }
            char child_path[256];
            snprintf(child_path, sizeof(child_path), "%s.%s", path, k);
            if (!validate_json_node(v, sub_schema, child_path, depth + 1, err_buf, err_cap)) {
                return false;
            }
        }
    }
    return true;
}

bool
pico_cli_validate_json_schema(const char*         text,
                              const csilk_json_t* schema,
                              char*               err_buf,
                              size_t              err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!text || !text[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "empty output");
        }
        return false;
    }
    const char* p = text;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    char* trimmed = NULL;
    if (strncmp(p, "```", 3) == 0) {
        const char* nl = strchr(p, '\n');
        if (nl) {
            const char* start = nl + 1;
            const char* end = strstr(start, "```");
            if (end && end > start) {
                size_t len = (size_t)(end - start);
                trimmed = (char*)malloc(len + 1);
                if (trimmed) {
                    memcpy(trimmed, start, len);
                    trimmed[len] = '\0';
                    p = trimmed;
                }
            }
        }
    }
    csilk_json_t* parsed = csilk_json_parse(p);
    free(trimmed);
    if (!parsed) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "output is not valid JSON");
        }
        return false;
    }
    bool ok = validate_json_node(parsed, schema, "$", 0, err_buf, err_cap);
    csilk_json_free(parsed);
    return ok;
}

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
        size_t need = strlen(prompt) +
                      (session_hook_ctx ? strlen(session_hook_ctx) + 32 : 0) +
                      (prompt_hook_ctx ? strlen(prompt_hook_ctx) + 32 : 0) + 16;
        effective_prompt = (char*)malloc(need);
        if (effective_prompt) {
            snprintf(effective_prompt, need, "%s", prompt);
            if (session_hook_ctx && session_hook_ctx[0]) {
                strcat(effective_prompt, "\n\n[SESSION HOOK CONTEXT]\n");
                strcat(effective_prompt, session_hook_ctx);
            }
            if (prompt_hook_ctx && prompt_hook_ctx[0]) {
                strcat(effective_prompt, "\n\n[PROMPT HOOK CONTEXT]\n");
                strcat(effective_prompt, prompt_hook_ctx);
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
                   "  --max-turns <n>        Max agent iterations (default: %d)\n",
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
    size_t      full_dlen = strlen(diff_text);
    bool        diff_trunc = full_dlen > 48000;
    size_t      dlen = diff_trunc ? 48000 : full_dlen;
    size_t      pcap = dlen + 1280;
    char*       prompt = (char*)malloc(pcap);
    if (!prompt) {
        coding_shell_result_free(&sres);
        pico_local_runtime_shutdown();
        return 1;
    }
    snprintf(prompt,
             pcap,
             "Perform a thorough, high-signal code review of the changes below.%s%s\n"
             "Focus on correctness bugs, security issues, edge cases, regressions, and missing tests.\n"
             "Cite concrete file paths and line numbers. Do NOT modify any files.\n%s%s\n"
             "Git diff:\n```diff\n%.*s\n```\n%s",
             review_title ? "\nTitle: " : "",
             review_title ? review_title : "",
             custom_note ? "\nAdditional instructions: " : "",
             custom_note ? custom_note : "",
             (int)dlen,
             diff_text,
             diff_trunc ? "[diff truncated at 48KB; use read_file / shell_exec to inspect remaining files]\n" : "");
    coding_shell_result_free(&sres);

    ai_approval_session_cache_t cache;
    ai_approval_session_cache_init(&cache);
    csilk_json_t* history = csilk_json_array();
    char*         last_msg = NULL;
    g_cli_verbose = opts.verbose;
    int           rc = coding_cli_run_single_turn(ws_real,
                                       NULL,
                                       0,
                                       AI_SANDBOX_READ_ONLY,
                                       AI_APPROVAL_ON_REQUEST,
                                       opts.provider,
                                       opts.model,
                                       opts.reasoning_effort,
                                       opts.max_turns,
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
