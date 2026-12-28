#include "cli/exec/coding_cli_repl_priv.h"

#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

coding_cli_repl_cmd_result_t
coding_cli_repl_priv_handle_cmd(coding_cli_repl_priv_state_t* st, const char* line)
{
    if (strcmp(line, "/exit") == 0 || strcmp(line, "/quit") == 0) {
        return CODING_CLI_REPL_CMD_EXIT;
    } else if (strcmp(line, "/help") == 0) {
        coding_cli_print_cli_usage();
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (line[0] == '!') {
        const char* cmd = line + 1;
        while (*cmd == ' ') {
            cmd++;
        }
        if (cmd[0]) {
            coding_shell_result_t sres;
            coding_shell_run(st->ws_real,
                             NULL,
                             cmd,
                             AI_SANDBOX_DANGER_FULL_ACCESS,
                             true,
                             60000,
                             &g_cli_cancel,
                             coding_cli_shell_print_chunk,
                             NULL,
                             &sres);
            printf("[exit %d%s%s]\n",
                   sres.exit_code,
                   sres.timed_out ? " timed out" : "",
                   sres.cancelled ? " cancelled" : "");
            coding_shell_result_free(&sres);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/clear") == 0) {
        csilk_json_free(st->history);
        st->history = csilk_json_array();
        st->last_prompt_tokens = 0;
        ai_approval_session_cache_clear(&st->cache);
        pico_undo_stack_clear(&st->undo_stack);
        pico_cli_session_generate_id(st->session_id, sizeof(st->session_id));
        free(st->last_failed_prompt);
        st->last_failed_prompt = NULL;
        st->total_tokens = 0;
        st->total_tool_calls = 0;
        st->total_cost = 0.0;
        printf("Conversation and session approvals cleared (new session: %s).\n", st->session_id);
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/mode") == 0) {
        printf("sandbox=%s approval=%s\n",
               ai_sandbox_mode_to_string(st->cur_sandbox),
               ai_approval_policy_to_string(st->cur_approval));
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/mode ", 6) == 0) {
        const char* m = line + 6;
        if (strcmp(m, "plan") == 0) {
            st->cur_sandbox = AI_SANDBOX_READ_ONLY;
            st->cur_approval = AI_APPROVAL_ON_REQUEST;
            printf("Mode: plan (read-only + on-request)\n");
        } else if (strcmp(m, "edit") == 0) {
            st->cur_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            st->cur_approval = AI_APPROVAL_ON_REQUEST;
            printf("Mode: edit (workspace-write + on-request)\n");
        } else if (strcmp(m, "auto") == 0 || strcmp(m, "yolo") == 0) {
            st->cur_sandbox = AI_SANDBOX_WORKSPACE_WRITE;
            st->cur_approval = AI_APPROVAL_NEVER;
            printf("Mode: auto (workspace-write + never)\n");
        } else {
            printf("Unknown mode: %s (expected plan | edit | auto)\n", m);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/cwd ", 5) == 0) {
        char next_real[PATH_MAX];
        if (realpath(line + 5, next_real)) {
            snprintf(st->ws_real, sizeof(st->ws_real), "%s", next_real);
            printf("Workspace changed to: %s\n", st->ws_real);
        } else {
            printf("Invalid directory: %s\n", line + 5);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/sandbox ", 9) == 0) {
        st->cur_sandbox = ai_sandbox_mode_from_string(line + 9);
        printf("Sandbox mode: %s\n", ai_sandbox_mode_to_string(st->cur_sandbox));
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/approval ", 10) == 0) {
        st->cur_approval = ai_approval_policy_from_string(line + 10);
        printf("Approval policy: %s\n", ai_approval_policy_to_string(st->cur_approval));
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/model") == 0) {
        char list_buf[2048];
        pico_cli_format_models_list(st->cur_provider, st->cur_model, list_buf, sizeof(list_buf));
        printf("%s\n", list_buf);
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/model ", 7) == 0) {
        const char* arg = line + 7;
        const char* slash = strchr(arg, '/');
        if (slash && slash > arg && slash[1]) {
            size_t plen = (size_t)(slash - arg);
            if (plen >= sizeof(st->cur_provider)) {
                plen = sizeof(st->cur_provider) - 1;
            }
            memcpy(st->cur_provider, arg, plen);
            st->cur_provider[plen] = '\0';
            snprintf(st->cur_model, sizeof(st->cur_model), "%s", slash + 1);
            printf("Provider/model set to: %s/%s\n", st->cur_provider, st->cur_model);
        } else {
            snprintf(st->cur_model, sizeof(st->cur_model), "%s", arg);
            printf("Model set to: %s\n", st->cur_model);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/provider") == 0) {
        char list_buf[2048];
        pico_cli_format_models_list(st->cur_provider, st->cur_model, list_buf, sizeof(list_buf));
        printf("%s\n", list_buf);
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/provider ", 10) == 0) {
        snprintf(st->cur_provider, sizeof(st->cur_provider), "%s", line + 10);
        printf("Provider set to: %s\n", st->cur_provider);
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/effort") == 0) {
        printf("Reasoning effort: %s\n", st->cur_effort[0] ? st->cur_effort : "auto");
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/effort ", 8) == 0) {
        const char* ef = line + 8;
        if (strcmp(ef, "auto") == 0) {
            st->cur_effort[0] = '\0';
            printf("Reasoning effort: auto\n");
        } else if (strcmp(ef, "low") == 0 || strcmp(ef, "medium") == 0 ||
                   strcmp(ef, "high") == 0) {
            snprintf(st->cur_effort, sizeof(st->cur_effort), "%s", ef);
            printf("Reasoning effort: %s\n", st->cur_effort);
        } else {
            printf("Invalid effort: %s (expected auto | low | medium | high)\n", ef);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/thinking") == 0) {
        st->cur_thinking = !st->cur_thinking;
        printf("Thinking mode: %s\n", st->cur_thinking ? "ON" : "OFF");
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/diff") == 0 || strncmp(line, "/diff ", 6) == 0) {
        if (strncmp(line, "/diff ", 6) == 0 && line[6]) {
            char escaped[PATH_MAX * 2];
            char cmd[PATH_MAX * 2 + 64];
            if (coding_cli_shell_escape_single_quoted(line + 6, escaped, sizeof(escaped))) {
                snprintf(cmd, sizeof(cmd), "git diff HEAD -- %s", escaped);
                coding_shell_result_t sres;
                coding_shell_run(st->ws_real,
                                 NULL,
                                 cmd,
                                 AI_SANDBOX_READ_ONLY,
                                 false,
                                 4000,
                                 NULL,
                                 coding_cli_shell_print_chunk,
                                 NULL,
                                 &sres);
                coding_shell_result_free(&sres);
            } else {
                printf("Path too long for /diff.\n");
            }
        } else {
            char* br = NULL;
            char* gstat = NULL;
            char* df = NULL;
            coding_get_git_diff(st->ws_real, &br, &gstat, &df);
            printf("Branch: %s\n%s\n%s\n", br ? br : "", gstat ? gstat : "", df ? df : "");
            free(br);
            free(gstat);
            free(df);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/undo") == 0) {
        char   summary[512] = {0};
        size_t hlen = csilk_json_array_size(st->history);
        int    cnt = pico_undo_pop_and_restore(&st->undo_stack, summary, sizeof(summary), &hlen);
        if (cnt > 0) {
            coding_cli_truncate_history_to(&st->history, hlen);
            coding_cli_plain_save_session(st->session_id,
                                          st->ws_real,
                                          st->cur_provider,
                                          st->cur_model,
                                          st->cur_sandbox,
                                          st->cur_approval,
                                          st->total_tokens,
                                          st->total_cost,
                                          st->history);
            printf("Undid %d file(s): %s\n", cnt, summary);
        } else {
            printf("Nothing to undo.\n");
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/compact") == 0 || strncmp(line, "/compact ", 9) == 0) {
        char touched[2048] = {0};
        pico_undo_format_touched_files(&st->undo_stack, touched, sizeof(touched));
        coding_compact_options_t copts;
        coding_compact_options_init(&copts);
        copts.trigger = CODING_COMPACT_TRIGGER_MANUAL;
        copts.focus = (strncmp(line, "/compact ", 9) == 0 && line[9]) ? line + 9 : NULL;
        copts.provider = st->cur_provider;
        copts.model = st->cur_model;
        copts.workspace_root = st->ws_real;
        copts.session_id = st->session_id;
        copts.modified_files_summary = touched;
        copts.context_window = st->cfg->context_window;
        copts.keep_min_messages = 4;
        copts.allow_llm = true;
        copts.run_hooks = true;

        coding_compact_result_t cres;
        if (coding_compact_history(&st->history, &copts, &cres) == 0 && cres.compacted) {
            st->last_prompt_tokens = 0;
            if (!st->opts->ephemeral) {
                coding_cli_plain_save_session(st->session_id,
                                              st->ws_real,
                                              st->cur_provider,
                                              st->cur_model,
                                              st->cur_sandbox,
                                              st->cur_approval,
                                              st->total_tokens,
                                              st->total_cost,
                                              st->history);
            }
            if (cres.tokens_before > cres.tokens_after && cres.tokens_before > 0) {
                size_t pct = ((cres.tokens_before - cres.tokens_after) * 100) / cres.tokens_before;
                printf("Compacted %zu message(s) (%s) (~%zu -> ~%zu est. tokens, -%zu%%).\n",
                       cres.messages_compacted,
                       cres.strategy_name,
                       cres.tokens_before,
                       cres.tokens_after,
                       pct);
            } else {
                printf("Compacted %zu message(s) (%s) (~%zu -> ~%zu est. tokens).\n",
                       cres.messages_compacted,
                       cres.strategy_name,
                       cres.tokens_before,
                       cres.tokens_after);
            }
        } else if (cres.blocked_by_hook) {
            printf("Compaction blocked by PreCompact hook: %s\n", cres.block_reason);
        } else {
            printf("Nothing to compact yet (%zu messages, ~%zu est. tokens).\n",
                   cres.messages_before,
                   coding_compact_effective_context_tokens(cres.tokens_before, st->last_prompt_tokens));
        }
        coding_compact_result_free(&cres);
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/fork") == 0) {
        pico_cli_session_generate_id(st->session_id, sizeof(st->session_id));
        if (!st->opts->ephemeral) {
            coding_cli_plain_save_session(st->session_id,
                                          st->ws_real,
                                          st->cur_provider,
                                          st->cur_model,
                                          st->cur_sandbox,
                                          st->cur_approval,
                                          st->total_tokens,
                                          st->total_cost,
                                          st->history);
        }
        printf("Forked current session into %s\n", st->session_id);
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/skills") == 0) {
        coding_skill_meta_t sk[CODING_SKILL_DISCOVER_MAX];
        size_t              cnt = coding_skills_discover(st->ws_real, sk, CODING_SKILL_DISCOVER_MAX);
        if (cnt == 0) {
            printf("No local SKILL.md entries found.\n");
        } else {
            for (size_t i = 0; i < cnt; i++) {
                printf("  - %s [%s]: %s\n",
                       sk[i].name,
                       sk[i].source,
                       sk[i].description[0] ? sk[i].description : "(no description)");
            }
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/mcp") == 0) {
        coding_local_mcp_server_info_t srvs[32];
        size_t                         cnt = coding_local_mcp_list_servers(st->ws_real, srvs, 32);
        if (cnt == 0) {
            printf("No local MCP servers configured.\n");
        } else {
            for (size_t i = 0; i < cnt; i++) {
                printf("  - %s [%s%s]: %s\n",
                       srvs[i].name,
                       srvs[i].transport,
                       srvs[i].enabled ? "" : ", disabled",
                       srvs[i].target);
            }
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/status") == 0 || strcmp(line, "/stats") == 0 ||
               strcmp(line, "/cost") == 0) {
        printf("Session:  %s\n"
               "Messages: %zu (~%zu est. tokens)\n"
               "Usage:    %d tokens, %d tool calls, $%.4f\n"
               "Mode:     %s / %s\n"
               "Model:    %s%s%s\n",
               st->session_id,
               csilk_json_array_size(st->history),
               pico_cli_estimate_history_tokens(st->history),
               st->total_tokens,
               st->total_tool_calls,
               st->total_cost,
               ai_sandbox_mode_to_string(st->cur_sandbox),
               ai_approval_policy_to_string(st->cur_approval),
               st->cur_provider[0] ? st->cur_provider : "default",
               st->cur_model[0] ? "/" : "",
               st->cur_model[0] ? st->cur_model : "");
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/sessions") == 0 || strcmp(line, "/sessions all") == 0) {
        bool all = (strcmp(line, "/sessions all") == 0);
        pico_cli_session_meta_t items[12];
        int cnt = pico_cli_session_list(all ? NULL : st->ws_real, items, 12);
        if (cnt == 0) {
            printf("No saved sessions found.\n");
        } else {
            for (int i = 0; i < cnt; i++) {
                printf("  [%d] %s  (%d msgs, %d tok)  %s\n",
                       i + 1,
                       items[i].id,
                       items[i].message_count,
                       items[i].total_tokens,
                       items[i].title[0] ? items[i].title : "(untitled)");
            }
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strncmp(line, "/resume ", 8) == 0) {
        const char* arg = line + 8;
        char        target[64] = {0};
        int         idx = atoi(arg);
        if (idx > 0 && idx <= 12) {
            pico_cli_session_meta_t items[12];
            int cnt = pico_cli_session_list(st->ws_real, items, 12);
            if (idx <= cnt) {
                snprintf(target, sizeof(target), "%s", items[idx - 1].id);
            }
        }
        if (!target[0]) {
            snprintf(target, sizeof(target), "%s", arg);
        }
        pico_cli_session_meta_t loaded;
        csilk_json_t*           lhist = NULL;
        if (pico_cli_session_load(target, &loaded, &lhist) == 0 && lhist) {
            csilk_json_free(st->history);
            st->history = lhist;
            snprintf(st->session_id, sizeof(st->session_id), "%s", loaded.id);
            st->total_tokens = loaded.total_tokens;
            st->total_cost = loaded.total_cost;
            pico_undo_stack_clear(&st->undo_stack);
            printf("Resumed session %s (%zu messages).\n",
                   st->session_id,
                   csilk_json_array_size(st->history));
        } else {
            printf("Session not found: %s\n", arg);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/export") == 0 || strncmp(line, "/export ", 8) == 0) {
        char out_path[PATH_MAX + 128];
        if (strncmp(line, "/export ", 8) == 0 && line[8]) {
            snprintf(out_path, sizeof(out_path), "%s", line + 8);
        } else {
            snprintf(out_path, sizeof(out_path), "%s/pico-session-%s.md", st->ws_real, st->session_id);
        }
        if (pico_cli_export_markdown(out_path, st->ws_real, st->cur_model, st->history) == 0) {
            printf("Exported session to %s\n", out_path);
        } else {
            printf("Failed to export session to %s\n", out_path);
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/init") == 0) {
        char agents_path[PATH_MAX + 32];
        snprintf(agents_path, sizeof(agents_path), "%s/AGENTS.md", st->ws_real);
        if (access(agents_path, F_OK) == 0) {
            printf("AGENTS.md already exists at %s\n", agents_path);
        } else {
            FILE* fp = fopen(agents_path, "wb");
            if (fp) {
                fprintf(fp,
                        "# AGENTS.md\n\n"
                        "## Build & Test\n"
                        "- Describe build and verification commands here.\n\n"
                        "## Conventions\n"
                        "- Keep edits minimal, idiomatic, and verified.\n");
                fclose(fp);
                printf("Created %s\n", agents_path);
            } else {
                printf("Failed to create %s\n", agents_path);
            }
        }
        return CODING_CLI_REPL_CMD_HANDLED;
    } else if (strcmp(line, "/retry") == 0) {
        return CODING_CLI_REPL_CMD_RETRY;
    }
    return CODING_CLI_REPL_CMD_PROMPT;
}
