#pragma once

#include "services/ai/coding/context/coding_types.h"
#include "services/ai/coding/hooks/coding_hooks.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CODING_PLUGIN_HOOK_MAX_TRUST 128
#define CODING_PLUGIN_HOOK_MAX_EVENTS 32
#define CODING_PLUGIN_HOOK_PATH_CAP 192
#define CODING_PLUGIN_HOOK_NAME_CAP 128

typedef struct {
    char event[64];
    char matcher[128];
    char command[512];
    int  timeout_ms;
} coding_plugin_hook_t;

typedef struct {
    coding_plugin_hook_t* items;
    size_t                count;
    size_t                cap;
} coding_plugin_hook_list_t;

typedef struct {
    char   ids[CODING_PLUGIN_HOOK_MAX_TRUST][CODING_PLUGIN_HOOK_PATH_CAP];
    char   hashes[CODING_PLUGIN_HOOK_MAX_TRUST][65];
    size_t count;
} coding_plugin_hook_trust_map_t;

typedef struct {
    char   plugin[CODING_PLUGIN_HOOK_NAME_CAP];
    char   marketplace[64];
    char   plugin_id[CODING_PLUGIN_HOOK_PATH_CAP];
    size_t hook_count;
    char   events[256];
    char   hash[65];
    bool   trusted;
} coding_plugin_hook_status_t;

bool coding_plugin_hook_id(const char* plugin,
                           const char* marketplace,
                           char*       out,
                           size_t      cap);

/* SHA-256 over sorted (event, matcher, command) triples; timeout ignored. */
char* coding_plugin_hook_set_hash(const coding_plugin_hook_t* hooks, size_t n);

void coding_plugin_hook_list_free(coding_plugin_hook_list_t* list);

bool coding_plugin_hook_scan_plugin(const char*               plugin_dir,
                                    const char*               plugin_id,
                                    coding_plugin_hook_list_t* out,
                                    char*                     err_buf,
                                    size_t                    err_cap);

/* Trust map persistence (<home>/plugins/hook_trust.json, 0600). */
char* coding_plugin_hook_trust_path(const char* home);
bool  coding_plugin_hook_trust_load(const char* home, coding_plugin_hook_trust_map_t* out);
void  coding_plugin_hook_trust_free(coding_plugin_hook_trust_map_t* map);
bool  coding_plugin_hook_trust_is_trusted(const coding_plugin_hook_trust_map_t* map,
                                          const char*                          plugin_id,
                                          const char*                          hash);
bool  coding_plugin_hook_trust_set(const char* home,
                                   const char* plugin_id,
                                   const char* hash);
bool  coding_plugin_hook_trust_remove(const char* home, const char* plugin_id);
void  coding_plugin_hook_trust_ensure_migrated(const char* home);

/* Discover installed plugin directories that ship hooks. */
bool coding_plugin_hook_discover(const char*                  home,
                                 coding_plugin_hook_status_t** out_statuses,
                                 size_t*                      out_count);
void coding_plugin_hook_status_free(coding_plugin_hook_status_t* st);
void coding_plugin_hook_status_list_free(coding_plugin_hook_status_t* sts, size_t n);

int coding_plugin_hook_trust_plugin(const char*                  home,
                                    const char*                  spec,
                                    bool                         trust,
                                    coding_plugin_hook_status_t* out,
                                    char*                        err_buf,
                                    size_t                       err_cap);

/* Merge trusted plugin hooks into a runtime hook table (respecting per-event caps). */
size_t coding_plugin_hooks_merge_trusted(const char* home, ai_coding_hooks_t* out);
bool   coding_plugin_hooks_resolve(const char*              home,
                                   const ai_coding_hooks_t* base,
                                   ai_coding_hooks_t*       merged);

#ifdef __cplusplus
}
#endif
