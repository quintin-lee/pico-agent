#include "services/ai/coding/tools/coding_tools_csv_agents_priv.h"
#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char  id[128];
    char  agent_id[32];
    char  status[24];
    char* summary;
    char  error[256];
    bool  launched;
    bool  finished;
} csv_job_item_t;

char*
coding_tool_exec_spawn_agents_on_csv(const ai_tool_t*         tool,
                                     const ai_tool_context_t* ctx,
                                     const csilk_json_t*      args)
{
    (void)tool;
    const char* csv_path = csilk_json_get_string(args, "csv_path");
    const char* instruction = csilk_json_get_string(args, "instruction");
    if (!csv_path || !csv_path[0] || !instruction || !instruction[0]) {
        return ai_tool_json_error("csv_path and instruction are required", 0);
    }

    const char* id_col = csilk_json_get_string(args, "id_column");
    const char* out_csv_rel = csilk_json_get_string(args, "output_csv_path");
    const char* role = csilk_json_get_string(args, "role");
    if (!role || !role[0]) {
        role = csilk_json_get_string(args, "agent_type");
    }
    if (!role || !role[0]) {
        role = "default";
    }
    const char* mode = csilk_json_get_string(args, "mode");
    if (!mode || !mode[0]) {
        mode = "read-only";
    }

    char resolved_in[PATH_MAX];
    char err_buf[256] = {0};
    if (coding_resolve_path_ex(ctx->workspace_root,
                               (const char* const*)ctx->extra_writable_dirs,
                               ctx->extra_writable_dir_count,
                               csv_path,
                               false,
                               false,
                               false,
                               resolved_in,
                               sizeof(resolved_in),
                               err_buf,
                               sizeof(err_buf)) != 0) {
        return ai_tool_json_error(err_buf[0] ? err_buf : "invalid csv_path", 0);
    }

    char resolved_out[PATH_MAX] = {0};
    if (out_csv_rel && out_csv_rel[0]) {
        if (ctx->sandbox_mode == AI_SANDBOX_READ_ONLY) {
            return ai_tool_json_error(
                "sandbox_mode is read-only; output_csv_path cannot be written", 0);
        }
        if (coding_resolve_path_ex(ctx->workspace_root,
                                   (const char* const*)ctx->extra_writable_dirs,
                                   ctx->extra_writable_dir_count,
                                   out_csv_rel,
                                   true,
                                   false,
                                   false,
                                   resolved_out,
                                   sizeof(resolved_out),
                                   err_buf,
                                   sizeof(err_buf)) != 0) {
            return ai_tool_json_error(err_buf[0] ? err_buf : "invalid output_csv_path", 0);
        }
    }

    char* raw_csv = read_entire_file(resolved_in, CSV_MAX_FILE_BYTES, NULL);
    if (!raw_csv) {
        return ai_tool_json_error("failed to read csv_path (missing or >512KB)", 0);
    }

    int max_items = (int)db_get_int(args, "max_items");
    if (max_items <= 0) {
        max_items = 32;
    }
    if (max_items > CSV_MAX_ROWS) {
        max_items = CSV_MAX_ROWS;
    }

    coding_tools_csv_agents_priv_table_t tbl;
    if (coding_tools_csv_agents_priv_parse_text(raw_csv, &tbl, (size_t)max_items) != 0) {
        free(raw_csv);
        return ai_tool_json_error("failed to parse CSV file", 0);
    }
    free(raw_csv);

    int sa_mc = 4, sa_md = 1, sa_mt = 10;
    coding_subagent_get_limits(&sa_mc, &sa_md, &sa_mt);
    if (sa_mc < 1) {
        sa_mc = 1;
    }
    int max_conc = (int)db_get_int(args, "max_concurrency");
    if (max_conc <= 0) {
        max_conc = sa_mc < 4 ? sa_mc : 4;
    }
    if (max_conc > sa_mc) {
        max_conc = sa_mc;
    }
    if (max_conc < 1) {
        max_conc = 1;
    }

    int max_rt_sec = (int)db_get_int(args, "max_runtime_seconds");
    if (max_rt_sec <= 0) {
        max_rt_sec = coding_subagent_get_job_max_runtime();
    }
    if (max_rt_sec < 5) {
        max_rt_sec = 5;
    }
    if (max_rt_sec > 300) {
        max_rt_sec = 300;
    }

    int id_col_idx = -1;
    if (id_col && id_col[0]) {
        for (size_t c = 0; c < tbl.col_count; c++) {
            if (tbl.headers[c] && strcmp(tbl.headers[c], id_col) == 0) {
                id_col_idx = (int)c;
                break;
            }
        }
    }

    csv_job_item_t* jobs = (csv_job_item_t*)calloc(tbl.row_count > 0 ? tbl.row_count : 1, sizeof(*jobs));
    if (!jobs) {
        coding_tools_csv_agents_priv_table_free(&tbl);
        return ai_tool_json_error("out of memory", 0);
    }
    for (size_t r = 0; r < tbl.row_count; r++) {
        if (id_col_idx >= 0 && tbl.rows[r][id_col_idx] && tbl.rows[r][id_col_idx][0]) {
            snprintf(jobs[r].id, sizeof(jobs[r].id), "%s", tbl.rows[r][id_col_idx]);
        } else {
            snprintf(jobs[r].id, sizeof(jobs[r].id), "row_%zu", r + 1);
        }
        snprintf(jobs[r].status, sizeof(jobs[r].status), "pending");
    }

    int64_t deadline_ms = coding_tools_csv_agents_priv_now_ms() + (int64_t)max_rt_sec * 1000LL;
    size_t  next_to_launch = 0;
    size_t  active = 0;
    size_t  completed = 0;
    size_t  failed = 0;
    bool    timed_out = false;
    bool    cancelled = false;

    while (next_to_launch < tbl.row_count || active > 0) {
        if (ctx->cancel_token && *ctx->cancel_token) {
            cancelled = true;
            break;
        }
        int64_t rem_ms = deadline_ms - coding_tools_csv_agents_priv_now_ms();
        if (rem_ms <= 0) {
            timed_out = true;
            break;
        }

        while (next_to_launch < tbl.row_count && active < (size_t)max_conc) {
            size_t r = next_to_launch++;
            char*  prompt = coding_tools_csv_agents_priv_render_template(instruction, &tbl, r);
            if (!prompt) {
                jobs[r].finished = true;
                snprintf(jobs[r].status, sizeof(jobs[r].status), "failed");
                snprintf(jobs[r].error, sizeof(jobs[r].error), "template render OOM");
                failed++;
                continue;
            }
            coding_subagent_spawn_opts_t sopts = {
                .user_id = (int)ctx->user_id,
                .task = prompt,
                .role = role,
                .nickname = jobs[r].id,
                .mode = mode,
                .workspace_root = ctx->workspace_root,
                .extra_writable_dirs = (const char* const*)ctx->extra_writable_dirs,
                .extra_writable_dir_count = ctx->extra_writable_dir_count,
                .parent_sandbox = ctx->sandbox_mode,
                .parent_approval = ctx->approval_policy,
                .execution_policy = ctx->execution_policy,
                .parent_agent_id = ctx->subagent_id,
                .parent_depth = ctx->subagent_depth,
                .max_depth_override = ctx->subagent_max_depth,
                .provider_id = ctx->provider_id,
                .parent_model_name = ctx->model_name,
                .enable_web_search = ctx->enable_web_search,
                .background = true,
            };
            coding_subagent_info_t info;
            memset(&info, 0, sizeof(info));
            char serr[256] = {0};
            if (coding_subagent_spawn(&sopts, &info, NULL, serr, sizeof(serr)) != 0) {
                free(prompt);
                jobs[r].finished = true;
                snprintf(jobs[r].status, sizeof(jobs[r].status), "failed");
                snprintf(jobs[r].error, sizeof(jobs[r].error), "%s", serr[0] ? serr : "spawn failed");
                failed++;
                continue;
            }
            free(prompt);
            jobs[r].launched = true;
            snprintf(jobs[r].agent_id, sizeof(jobs[r].agent_id), "%s", info.agent_id);
            snprintf(jobs[r].status, sizeof(jobs[r].status), "running");
            active++;
        }

        if (active == 0) {
            continue;
        }

        const char* active_ids[CODING_SUBAGENT_MAX_SLOTS];
        size_t      active_jobs[CODING_SUBAGENT_MAX_SLOTS];
        size_t      act_n = 0;
        for (size_t r = 0; r < tbl.row_count && act_n < CODING_SUBAGENT_MAX_SLOTS; r++) {
            if (jobs[r].launched && !jobs[r].finished) {
                active_ids[act_n] = jobs[r].agent_id;
                active_jobs[act_n] = r;
                act_n++;
            }
        }
        int slice_ms = rem_ms > 5000 ? 5000 : (int)(rem_ms < 100 ? 100 : rem_ms);
        coding_subagent_info_t infos[CODING_SUBAGENT_MAX_SLOTS];
        char*                  summaries[CODING_SUBAGENT_MAX_SLOTS];
        memset(summaries, 0, sizeof(summaries));
        size_t wcnt = 0;
        bool   wto = false;
        (void)coding_subagent_wait_cancel(active_ids,
                                          act_n,
                                          false,
                                          slice_ms,
                                          infos,
                                          summaries,
                                          CODING_SUBAGENT_MAX_SLOTS,
                                          &wcnt,
                                          &wto,
                                          ctx->cancel_token,
                                          NULL,
                                          0);
        for (size_t i = 0; i < wcnt; i++) {
            if (infos[i].status == CODING_SUBAGENT_RUNNING) {
                free(summaries[i]);
                continue;
            }
            for (size_t a = 0; a < act_n; a++) {
                size_t jr = active_jobs[a];
                if (strcmp(jobs[jr].agent_id, infos[i].agent_id) == 0 && !jobs[jr].finished) {
                    jobs[jr].finished = true;
                    snprintf(jobs[jr].status,
                             sizeof(jobs[jr].status),
                             "%s",
                             coding_subagent_status_to_string(infos[i].status));
                    jobs[jr].summary = summaries[i];
                    summaries[i] = NULL;
                    if (infos[i].error[0]) {
                        snprintf(jobs[jr].error, sizeof(jobs[jr].error), "%s", infos[i].error);
                    }
                    if (infos[i].status == CODING_SUBAGENT_COMPLETED) {
                        completed++;
                    } else {
                        failed++;
                    }
                    active--;
                    (void)coding_subagent_close(jobs[jr].agent_id, NULL, 0);
                    break;
                }
            }
            free(summaries[i]);
        }
    }

    /* Cancel & close any remaining active workers on timeout/cancel */
    for (size_t r = 0; r < tbl.row_count; r++) {
        if (jobs[r].launched && !jobs[r].finished) {
            (void)coding_subagent_close(jobs[r].agent_id, NULL, 0);
            jobs[r].finished = true;
            snprintf(jobs[r].status, sizeof(jobs[r].status), "%s", cancelled ? "cancelled" : "timeout");
            snprintf(jobs[r].error, sizeof(jobs[r].error), "%s", cancelled ? "cancelled" : "batch timeout");
            failed++;
        } else if (!jobs[r].launched && !jobs[r].finished) {
            jobs[r].finished = true;
            snprintf(jobs[r].status, sizeof(jobs[r].status), "%s", cancelled ? "cancelled" : "timeout");
            failed++;
        }
    }

    bool out_written = false;
    if (resolved_out[0]) {
        char tmp_out[PATH_MAX + 32];
        snprintf(tmp_out, sizeof(tmp_out), "%s.tmp.%ld", resolved_out, (long)getpid());
        if (ensure_parent_dirs(resolved_out) == 0) {
            FILE* fp = fopen(tmp_out, "wb");
            if (fp) {
                fputs("id,status,summary,error\n", fp);
                for (size_t r = 0; r < tbl.row_count; r++) {
                    coding_tools_csv_agents_priv_write_escaped_field(fp, jobs[r].id);
                    fputc(',', fp);
                    coding_tools_csv_agents_priv_write_escaped_field(fp, jobs[r].status);
                    fputc(',', fp);
                    coding_tools_csv_agents_priv_write_escaped_field(
                        fp, jobs[r].summary ? jobs[r].summary : "");
                    fputc(',', fp);
                    coding_tools_csv_agents_priv_write_escaped_field(fp, jobs[r].error);
                    fputc('\n', fp);
                }
                if (fclose(fp) == 0 && rename(tmp_out, resolved_out) == 0) {
                    out_written = true;
                } else {
                    (void)unlink(tmp_out);
                }
            }
        }
    }

    csilk_json_t* res = csilk_json_object();
    csilk_json_add_bool(res, "ok", (failed == 0 && !timed_out && !cancelled));
    csilk_json_add_number(res, "total", (double)tbl.row_count);
    csilk_json_add_number(res, "completed", (double)completed);
    csilk_json_add_number(res, "failed", (double)failed);
    csilk_json_add_bool(res, "timed_out", timed_out);
    csilk_json_add_bool(res, "cancelled", cancelled);
    if (out_written) {
        csilk_json_add_string(res, "output_csv_path", make_relative_display(ctx->workspace_root, resolved_out));
    }
    csilk_json_t* items = csilk_json_array();
    for (size_t r = 0; r < tbl.row_count; r++) {
        csilk_json_t* it = csilk_json_object();
        csilk_json_add_number(it, "row", (double)(r + 1));
        csilk_json_add_string(it, "id", jobs[r].id);
        csilk_json_add_string(it, "status", jobs[r].status);
        csilk_json_add_string(it, "summary", jobs[r].summary ? jobs[r].summary : "");
        if (jobs[r].error[0]) {
            csilk_json_add_string(it, "error", jobs[r].error);
        }
        csilk_json_array_append(items, it);
        free(jobs[r].summary);
    }
    csilk_json_add_array(res, "items", items);
    free(jobs);
    coding_tools_csv_agents_priv_table_free(&tbl);
    return ai_tool_json_serialize_free(res);
}
