#pragma once

#include "cli/app_server/host/thread_host_ext_priv.h"
#include "services/ai/coding/hooks/coding_plugin_hooks.h"

void th_plugins_annotate_hooks(const coding_plugin_hook_status_t* sts,
                               size_t n,
                               const char* id,
                               csilk_json_t* out);
