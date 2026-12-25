#pragma once

#include "services/ai/coding/subagent/coding_subagent.h"

#include <stdbool.h>

bool coding_subagent_defs_priv_parse_md_file(const char*            path,
                                            const char*            source,
                                            bool                   workspace_restricted,
                                            coding_subagent_def_t* out);

void coding_subagent_defs_priv_apply_json_overlay(const csilk_json_t*    doc,
                                                  bool                   workspace_restricted,
                                                  coding_subagent_def_t* out);

bool coding_subagent_defs_priv_parse_json_obj(const csilk_json_t*    doc,
                                              const char*            default_name,
                                              const char*            path,
                                              const char*            source,
                                              bool                   workspace_restricted,
                                              coding_subagent_def_t* out);

bool coding_subagent_defs_priv_parse_toml_file(const char*            path,
                                              const char*            source,
                                              bool                   workspace_restricted,
                                              coding_subagent_def_t* out);
