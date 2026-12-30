#include "services/ai/coding/hooks/coding_plugin_hooks_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char* name;
    char (*cmds)[512];
    char (*matchers)[128];
    size_t* count;
} event_slot_t;

static size_t
build_slots(ai_coding_hooks_t* hk, event_slot_t* slots)
{
    size_t i = 0;
    slots[i++] = (event_slot_t){"pre_tool_use", hk->pre_tool_use, hk->pre_tool_matchers,
                                &hk->pre_tool_use_count};
    slots[i++] = (event_slot_t){"post_tool_use", hk->post_tool_use, hk->post_tool_matchers,
                                &hk->post_tool_use_count};
    slots[i++] = (event_slot_t){"stop", hk->stop, NULL, &hk->stop_count};
    slots[i++] = (event_slot_t){"pre_compact", hk->pre_compact, NULL, &hk->pre_compact_count};
    slots[i++] = (event_slot_t){"post_compact", hk->post_compact, NULL, &hk->post_compact_count};
    slots[i++] = (event_slot_t){"session_start", hk->session_start, NULL,
                                &hk->session_start_count};
    slots[i++] = (event_slot_t){"session_end", hk->session_end, NULL, &hk->session_end_count};
    slots[i++] = (event_slot_t){"user_prompt_submit", hk->user_prompt_submit, NULL,
                                &hk->user_prompt_submit_count};
    slots[i++] = (event_slot_t){"subagent_start", hk->subagent_start,
                                hk->subagent_start_matchers, &hk->subagent_start_count};
    slots[i++] = (event_slot_t){"subagent_stop", hk->subagent_stop, hk->subagent_stop_matchers,
                                &hk->subagent_stop_count};
    slots[i++] = (event_slot_t){"permission_request", hk->permission_request,
                                hk->permission_request_matchers, &hk->permission_request_count};
    slots[i++] = (event_slot_t){"notification", hk->notification, hk->notification_matchers,
                                &hk->notification_count};
    slots[i++] = (event_slot_t){"elicitation", hk->elicitation, hk->elicitation_matchers,
                                &hk->elicitation_count};
    return i;
}

static void
append_plugin_hooks(const coding_plugin_hook_list_t* list, ai_coding_hooks_t* out)
{
    if (!list || !out) {
        return;
    }
    event_slot_t slots[13];
    size_t nslots = build_slots(out, slots);
    for (size_t hi = 0; hi < list->count; hi++) {
        const coding_plugin_hook_t* h = &list->items[hi];
        for (size_t si = 0; si < nslots; si++) {
            event_slot_t* s = &slots[si];
            if (strcmp(s->name, h->event) != 0) {
                continue;
            }
            if (*s->count >= AI_MAX_HOOK_CMDS) {
                break;
            }
            size_t idx = (*s->count)++;
            snprintf(s->cmds[idx], 512, "%s", h->command);
            if (s->matchers) {
                snprintf(s->matchers[idx], 128, "%s", h->matcher);
            }
            break;
        }
    }
}

static size_t
merge_trusted_impl(const char* home, ai_coding_hooks_t* out)
{
    if (!home || !home[0] || !out) {
        return 0;
    }
    coding_plugin_hook_trust_map_t map;
    memset(&map, 0, sizeof(map));
    if (!coding_plugin_hook_trust_load(home, &map) || map.count == 0) {
        return 0;
    }
    coding_plugin_hook_status_t* sts = NULL;
    size_t                        n = 0;
    if (!coding_plugin_hook_discover(home, &sts, &n)) {
        return 0;
    }
    size_t merged_plugins = 0;
    for (size_t i = 0; i < n; i++) {
        if (!sts[i].trusted) {
            continue;
        }
        char pdir[1024];
        const char* at = strchr(sts[i].plugin_id, '@');
        if (!at) {
            continue;
        }
        size_t plen = (size_t)(at - sts[i].plugin_id);
        if (plen == 0 || plen >= sizeof(pdir)) {
            continue;
        }
        char dirname[CODING_PLUGIN_HOOK_PATH_CAP];
        memcpy(dirname, sts[i].plugin_id, plen);
        dirname[plen] = '\0';
        snprintf(pdir, sizeof(pdir), "%s/plugins/%s", home, dirname);
        coding_plugin_hook_list_t list;
        memset(&list, 0, sizeof(list));
        if (coding_plugin_hook_scan_plugin(pdir, sts[i].plugin_id, &list, NULL, 0)) {
            append_plugin_hooks(&list, out);
            merged_plugins++;
        }
        coding_plugin_hook_list_free(&list);
    }
    coding_plugin_hook_status_list_free(sts, n);
    return merged_plugins;
}

size_t
coding_plugin_hooks_merge_trusted(const char* home, ai_coding_hooks_t* out)
{
    return merge_trusted_impl(home, out);
}

bool
coding_plugin_hooks_resolve(const char*              home,
                            const ai_coding_hooks_t* base,
                            ai_coding_hooks_t*       merged)
{
    if (!merged) {
        return false;
    }
    if (base) {
        *merged = *base;
    } else {
        memset(merged, 0, sizeof(*merged));
    }
    (void)merge_trusted_impl(home, merged);
    return true;
}
