#pragma once

#include "cli/tui/coding_tui_priv.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

extern void coding_tui_worker_priv_run_pre_turn_compact(tui_app_t*    app,
                                                        csilk_json_t* pre_hcopy,
                                                        const char*   prov_copy,
                                                        const char*   mod_copy,
                                                        const char*   ws_copy,
                                                        const char*   sid_copy_pre,
                                                        const char*   plan_copy_pre,
                                                        const char*   touched_copy_pre,
                                                        int           cfg_cw,
                                                        int           ac_pct);

extern bool coding_tui_worker_priv_expand_prompt(tui_app_t* app,
                                                 const char* ws_copy,
                                                 const char* sid_copy_pre,
                                                 const char* prov_copy,
                                                 const char* mod_copy,
                                                 char*       raw_prompt,
                                                 char*       ss_hook_ctx,
                                                 const char  img_copies[AI_VISION_MAX_IMAGES][PATH_MAX],
                                                 size_t      img_cnt,
                                                 char**      out_expanded,
                                                 char**      out_prompt_for_retry);

extern void coding_tui_worker_priv_finalize_turn(tui_app_t*                 app,
                                                 ai_runtime_context_t*      rctx,
                                                 const ai_runtime_status_t* status,
                                                 const char*                ws_copy,
                                                 char*                      prompt_for_retry,
                                                 const char                 img_copies[AI_VISION_MAX_IMAGES][PATH_MAX],
                                                 const bool*                img_pasted,
                                                 size_t                     img_cnt,
                                                 size_t                     pre_turn_hist_len);
