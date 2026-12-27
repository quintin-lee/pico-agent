/**
 * @file coding_tools_patch_verify.c
 * @brief Optional post-edit verification command runner for apply_patch.
 */
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/tools/coding_tools_diff.h"

#include <stdint.h>
#include <string.h>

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
    csilk_json_t* vo = csilk_json_object();
    csilk_json_add_string(vo, "command", verify_cmd);
    csilk_json_add_bool(vo, "ok", ok);
    csilk_json_add_number(vo, "exit_code", (double)sres.exit_code);
    csilk_json_add_bool(vo, "timed_out", sres.timed_out);
    csilk_json_add_bool(vo, "cancelled", sres.cancelled);
    csilk_json_add_number(vo, "duration_ms", (double)dt);
    csilk_json_add_string(vo, "stdout", sres.stdout_buf ? sres.stdout_buf : "");
    csilk_json_add_string(vo, "stderr", sres.stderr_buf ? sres.stderr_buf : "");
    if (sres.log_path[0]) {
        csilk_json_add_string(vo, "log_path", sres.log_path);
    }
    coding_shell_result_free(&sres);
    csilk_json_add_object(res, "verify", vo);
}
