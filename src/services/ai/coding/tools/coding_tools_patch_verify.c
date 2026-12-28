/**
 * @file coding_tools_patch_verify.c
 * @brief Optional post-edit verification command runner for apply_patch.
 */
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/tools/coding_tools_diff.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PATCH_VERIFY_OK_MAX_BYTES   512
#define PATCH_VERIFY_FAIL_MAX_BYTES 4096

static size_t
utf8_back_boundary(const char* s, size_t idx)
{
    while (idx > 0 && ((unsigned char)s[idx] & 0xC0) == 0x80) {
        idx--;
    }
    return idx;
}

static size_t
utf8_fwd_boundary(const char* s, size_t idx, size_t len)
{
    while (idx < len && ((unsigned char)s[idx] & 0xC0) == 0x80) {
        idx++;
    }
    return idx;
}

static void
add_verify_stream(csilk_json_t* vo,
                  const char*   key,
                  const char*   trunc_key,
                  const char*   bytes_key,
                  const char*   raw,
                  size_t        budget,
                  bool          ok,
                  const char*   log_path)
{
    const char* s = raw ? raw : "";
    size_t      len = strlen(s);
    if (len <= budget) {
        csilk_json_add_string(vo, key, s);
        return;
    }
    size_t head_b = ok ? (budget / 4) : (budget / 4);
    if (head_b > len) {
        head_b = len;
    }
    size_t head_end = utf8_back_boundary(s, head_b);
    size_t tail_budget = (budget > head_end) ? (budget - head_end) : 0;
    size_t tail_start = (len > tail_budget) ? (len - tail_budget) : 0;
    if (tail_start < head_end) {
        tail_start = head_end;
    }
    tail_start = utf8_fwd_boundary(s, tail_start, len);
    size_t omitted = (tail_start > head_end) ? (tail_start - head_end) : 0;

    char marker[320];
    int  mlen = (log_path && log_path[0])
                    ? snprintf(marker,
                               sizeof(marker),
                               "\n... [truncated %zu of %zu bytes; full log: %.180s] ...\n",
                               omitted,
                               len,
                               log_path)
                    : snprintf(marker,
                               sizeof(marker),
                               "\n... [truncated %zu of %zu bytes] ...\n",
                               omitted,
                               len);
    if (mlen < 0) {
        mlen = 0;
    }
    size_t tail_len = len - tail_start;
    size_t total = head_end + (size_t)mlen + tail_len;
    char*  buf = (char*)malloc(total + 1);
    if (!buf) {
        csilk_json_add_string(vo, key, s);
        return;
    }
    memcpy(buf, s, head_end);
    memcpy(buf + head_end, marker, (size_t)mlen);
    memcpy(buf + head_end + (size_t)mlen, s + tail_start, tail_len);
    buf[total] = '\0';
    csilk_json_add_string(vo, key, buf);
    csilk_json_add_bool(vo, trunc_key, true);
    csilk_json_add_number(vo, bytes_key, (double)len);
    free(buf);
}

void
coding_run_apply_patch_verify(const ai_tool_context_t* ctx,
                              const char*              verify_cmd,
                              int                      timeout_ms,
                              csilk_json_t*            res)
{
    if (!ctx || !verify_cmd || !verify_cmd[0] || !res) {
        return;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 60000;
    }
    if (timeout_ms > 180000) {
        timeout_ms = 180000;
    }
    bool allow_net = coding_sandbox_get_default_network_access();
    int64_t t0 = coding_rc_now_ms();
    coding_shell_result_t sres;
    coding_shell_run_ex(ctx->workspace_root,
                        (const char* const*)ctx->extra_writable_dirs,
                        ctx->extra_writable_dir_count,
                        NULL,
                        verify_cmd,
                        ctx->sandbox_mode,
                        allow_net,
                        timeout_ms,
                        ctx->cancel_token,
                        NULL,
                        NULL,
                        &sres);
    int64_t dt = coding_rc_now_ms() - t0;
    bool ok = (!sres.timed_out && !sres.cancelled && sres.exit_code == 0);
    size_t stream_budget = ok ? PATCH_VERIFY_OK_MAX_BYTES : PATCH_VERIFY_FAIL_MAX_BYTES;
    char summary[96];
    if (sres.cancelled) {
        snprintf(summary, sizeof(summary), "CANCEL (%lldms)", (long long)dt);
    } else if (sres.timed_out) {
        snprintf(summary, sizeof(summary), "TIMEOUT (%lldms)", (long long)dt);
    } else if (ok) {
        snprintf(summary, sizeof(summary), "PASS (%lldms)", (long long)dt);
    } else {
        snprintf(summary, sizeof(summary), "FAIL (exit %d, %lldms)", sres.exit_code, (long long)dt);
    }
    csilk_json_t* vo = csilk_json_object();
    csilk_json_add_string(vo, "command", verify_cmd);
    csilk_json_add_bool(vo, "ok", ok);
    csilk_json_add_number(vo, "exit_code", (double)sres.exit_code);
    csilk_json_add_bool(vo, "timed_out", sres.timed_out);
    csilk_json_add_bool(vo, "cancelled", sres.cancelled);
    csilk_json_add_number(vo, "duration_ms", (double)dt);
    csilk_json_add_string(vo, "summary", summary);
    add_verify_stream(vo, "stdout", "stdout_truncated", "stdout_bytes",
                      sres.stdout_buf, stream_budget, ok, sres.log_path);
    add_verify_stream(vo, "stderr", "stderr_truncated", "stderr_bytes",
                      sres.stderr_buf, stream_budget, ok, sres.log_path);
    if (sres.log_path[0]) {
        csilk_json_add_string(vo, "log_path", sres.log_path);
    }
    coding_shell_result_free(&sres);
    csilk_json_add_object(res, "verify", vo);
}
