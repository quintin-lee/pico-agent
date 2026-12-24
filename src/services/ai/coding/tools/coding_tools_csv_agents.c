#include "services/ai/coding/tools/coding_tools_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/tools/tool_helpers.h"
#include "common/db.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CSV_MAX_FILE_BYTES (512 * 1024)
#define CSV_MAX_COLS       32
#define CSV_MAX_ROWS       64

typedef struct {
    char*  headers[CSV_MAX_COLS];
    size_t col_count;
    char** rows[CSV_MAX_ROWS];
    size_t row_count;
} csv_table_t;

static void
csv_table_free(csv_table_t* t)
{
    if (!t) {
        return;
    }
    for (size_t c = 0; c < t->col_count; c++) {
        free(t->headers[c]);
    }
    for (size_t r = 0; r < t->row_count; r++) {
        if (t->rows[r]) {
            for (size_t c = 0; c < t->col_count; c++) {
                free(t->rows[r][c]);
            }
            free(t->rows[r]);
        }
    }
    memset(t, 0, sizeof(*t));
}

static bool
csv_parse_field(const char** pp, char** out_val, bool* out_eol, bool* out_eof)
{
    const char* p = *pp;
    *out_eol = false;
    *out_eof = false;
    *out_val = NULL;

    size_t cap = 64;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        return false;
    }
    bool in_quotes = false;
    if (*p == '"') {
        in_quotes = true;
        p++;
    }
    while (*p) {
        char ch = *p;
        if (in_quotes) {
            if (ch == '"') {
                if (p[1] == '"') {
                    ch = '"';
                    p += 2;
                } else {
                    in_quotes = false;
                    p++;
                    continue;
                }
            } else {
                p++;
            }
        } else {
            if (ch == ',') {
                p++;
                break;
            }
            if (ch == '\r') {
                p++;
                if (*p == '\n') {
                    p++;
                }
                *out_eol = true;
                break;
            }
            if (ch == '\n') {
                p++;
                *out_eol = true;
                break;
            }
            p++;
        }
        if (len + 2 > cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return false;
            }
            buf = nb;
        }
        buf[len++] = ch;
    }
    if (*p == '\0' && !*out_eol) {
        *out_eof = true;
    }
    buf[len] = '\0';
    *pp = p;
    *out_val = buf;
    return true;
}

static int
csv_parse_text(const char* text, csv_table_t* out, size_t max_rows)
{
    memset(out, 0, sizeof(*out));
    if (!text || !text[0]) {
        return -1;
    }
    if (max_rows == 0 || max_rows > CSV_MAX_ROWS) {
        max_rows = CSV_MAX_ROWS;
    }
    const char* p = text;
    /* Skip UTF-8 BOM if present */
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }

    /* Header row */
    while (*p && out->col_count < CSV_MAX_COLS) {
        char* val = NULL;
        bool  eol = false;
        bool  eof = false;
        if (!csv_parse_field(&p, &val, &eol, &eof)) {
            csv_table_free(out);
            return -1;
        }
        out->headers[out->col_count++] = val;
        if (eol || eof) {
            break;
        }
    }
    if (out->col_count == 0) {
        return -1;
    }

    /* Data rows */
    while (*p && out->row_count < max_rows) {
        if (*p == '\r' || *p == '\n') {
            p++;
            continue;
        }
        char** row = (char**)calloc(out->col_count, sizeof(char*));
        if (!row) {
            csv_table_free(out);
            return -1;
        }
        size_t c = 0;
        bool   eol = false;
        bool   eof = false;
        while (c < out->col_count) {
            char* val = NULL;
            if (!csv_parse_field(&p, &val, &eol, &eof)) {
                for (size_t k = 0; k < c; k++) free(row[k]);
                free(row);
                csv_table_free(out);
                return -1;
            }
            row[c++] = val;
            if (eol || eof) {
                break;
            }
        }
        /* Consume any extra columns beyond col_count on this line */
        while (!eol && !eof && *p) {
            char* drop = NULL;
            if (!csv_parse_field(&p, &drop, &eol, &eof)) {
                break;
            }
            free(drop);
        }
        for (; c < out->col_count; c++) {
            row[c] = strdup("");
        }
        out->rows[out->row_count++] = row;
    }
    return 0;
}

static char*
csv_render_template(const char* tmpl, const csv_table_t* tbl, size_t row_idx)
{
    size_t cap = strlen(tmpl) + 256;
    size_t len = 0;
    char*  out = (char*)malloc(cap);
    if (!out) {
        return NULL;
    }
    const char* p = tmpl;
    while (*p) {
        if (*p == '{') {
            const char* end = strchr(p + 1, '}');
            if (end && end > p + 1 && (size_t)(end - (p + 1)) < 128) {
                char   key[128];
                size_t klen = (size_t)(end - (p + 1));
                memcpy(key, p + 1, klen);
                key[klen] = '\0';
                const char* repl = NULL;
                for (size_t c = 0; c < tbl->col_count; c++) {
                    if (tbl->headers[c] && strcmp(tbl->headers[c], key) == 0) {
                        repl = tbl->rows[row_idx][c] ? tbl->rows[row_idx][c] : "";
                        break;
                    }
                }
                if (repl) {
                    size_t rlen = strlen(repl);
                    while (len + rlen + 1 > cap) {
                        cap *= 2;
                        char* nb = (char*)realloc(out, cap);
                        if (!nb) {
                            free(out);
                            return NULL;
                        }
                        out = nb;
                    }
                    memcpy(out + len, repl, rlen);
                    len += rlen;
                    p = end + 1;
                    continue;
                }
            }
        }
        if (len + 2 > cap) {
            cap *= 2;
            char* nb = (char*)realloc(out, cap);
            if (!nb) {
                free(out);
                return NULL;
            }
            out = nb;
        }
        out[len++] = *p++;
    }
    out[len] = '\0';
    return out;
}

static void
csv_write_escaped_field(FILE* fp, const char* s)
{
    if (!s) {
        return;
    }
    bool need_q = false;
    for (const char* p = s; *p; p++) {
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
            need_q = true;
            break;
        }
    }
    if (!need_q) {
        fputs(s, fp);
        return;
    }
    fputc('"', fp);
    for (const char* p = s; *p; p++) {
        if (*p == '"') {
            fputs("\"\"", fp);
        } else {
            fputc(*p, fp);
        }
    }
    fputc('"', fp);
}

static int64_t
csv_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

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

    csv_table_t tbl;
    if (csv_parse_text(raw_csv, &tbl, (size_t)max_items) != 0) {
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
        csv_table_free(&tbl);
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

    int64_t deadline_ms = csv_now_ms() + (int64_t)max_rt_sec * 1000LL;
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
        int64_t rem_ms = deadline_ms - csv_now_ms();
        if (rem_ms <= 0) {
            timed_out = true;
            break;
        }

        while (next_to_launch < tbl.row_count && active < (size_t)max_conc) {
            size_t r = next_to_launch++;
            char*  prompt = csv_render_template(instruction, &tbl, r);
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
                    csv_write_escaped_field(fp, jobs[r].id);
                    fputc(',', fp);
                    csv_write_escaped_field(fp, jobs[r].status);
                    fputc(',', fp);
                    csv_write_escaped_field(fp, jobs[r].summary ? jobs[r].summary : "");
                    fputc(',', fp);
                    csv_write_escaped_field(fp, jobs[r].error);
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
    csv_table_free(&tbl);
    return ai_tool_json_serialize_free(res);
}
