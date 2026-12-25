#pragma once

#include <stdbool.h>
#include <stddef.h>

void coding_subagent_runner_priv_collect_worktree_diff(const char* worktree_path,
                                                       char*       out_buf,
                                                       size_t      out_cap);

void coding_subagent_runner_priv_on_tool_call(const char* id,
                                              const char* name,
                                              const char* args_json,
                                              void*       udata);

void coding_subagent_runner_priv_on_tool_result(const char* id,
                                                const char* name,
                                                const char* result_json,
                                                void*       udata);

bool coding_subagent_runner_priv_on_steer_poll(char* out_msg, size_t cap, void* udata);

void coding_subagent_runner_priv_on_file_diff(const char* call_id,
                                              const char* path,
                                              const char* diff_text,
                                              void*       udata);
