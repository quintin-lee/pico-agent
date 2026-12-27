/**
 * @file tool_feedback.c
 * @brief Name similarity helpers and unknown-tool feedback (with closest
 *        registered tool suggestion). Path feedback lives in
 *        tool_feedback_path.c.
 */
#include "services/ai/tools/tool_feedback.h"
#include "services/ai/tools/tool_feedback_priv.h"
#include "services/ai/tools/registry.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define FEEDBACK_NAME_MAX 255

int
ai_tool_feedback_levenshtein_ci(const char* a, const char* b, int limit)
{
    size_t alen = a ? strlen(a) : 0;
    size_t blen = b ? strlen(b) : 0;
    if (alen > FEEDBACK_NAME_MAX) {
        alen = FEEDBACK_NAME_MAX;
    }
    if (blen > FEEDBACK_NAME_MAX) {
        blen = FEEDBACK_NAME_MAX;
    }
    if (alen == 0) {
        return (int)blen;
    }
    if (blen == 0) {
        return (int)alen;
    }
    int prev[FEEDBACK_NAME_MAX + 1];
    int cur[FEEDBACK_NAME_MAX + 1];
    for (size_t j = 0; j <= blen; j++) {
        prev[j] = (int)j;
    }
    for (size_t i = 1; i <= alen; i++) {
        cur[0] = (int)i;
        int row_min = cur[0];
        for (size_t j = 1; j <= blen; j++) {
            int cost =
                (tolower((unsigned char)a[i - 1]) == tolower((unsigned char)b[j - 1])) ? 0 : 1;
            int del = prev[j] + 1;
            int ins = cur[j - 1] + 1;
            int sub = prev[j - 1] + cost;
            int v = del < ins ? del : ins;
            if (sub < v) {
                v = sub;
            }
            cur[j] = v;
            if (v < row_min) {
                row_min = v;
            }
        }
        if (row_min > limit) {
            return limit + 1;
        }
        memcpy(prev, cur, (blen + 1) * sizeof(int));
    }
    return prev[blen];
}

int
ai_tool_feedback_name_score(const char* base, const char* entry)
{
    if (!base || !base[0] || !entry || !entry[0]) {
        return -1;
    }
    if (strcmp(base, entry) == 0) {
        return -1; /* identical name is not a suggestion */
    }
    if (strcasecmp(base, entry) == 0) {
        return 0;
    }
    size_t bl = strlen(base);
    size_t el = strlen(entry);
    if (bl >= 2 && el >= 2) {
        if (strncasecmp(entry, base, bl) == 0 || strncasecmp(base, entry, el) == 0) {
            return 1;
        }
        if (strcasestr(entry, base) != NULL || strcasestr(base, entry) != NULL) {
            return 2;
        }
    }
    int lim = (int)(bl / 3) + 1;
    if (lim > 3) {
        lim = 3;
    }
    if (lim < 1) {
        lim = 1;
    }
    int d = ai_tool_feedback_levenshtein_ci(base, entry, lim);
    if (d <= lim) {
        return 10 + d;
    }
    return -1;
}

size_t
ai_tool_feedback_suggestions_cap(const char* lead, const char* req)
{
    return (lead ? strlen(lead) : 0) + (req ? strlen(req) : 0) + 120;
}

char*
ai_tool_feedback_unknown_tool(const char*        tool_name,
                              const char* const* names,
                              size_t             count)
{
    const char* req = (tool_name && tool_name[0]) ? tool_name : "(empty)";
    const char* best = NULL;
    int         best_score = -1;
    if (names) {
        for (size_t i = 0; i < count; i++) {
            const char* nm = names[i];
            if (!nm || !nm[0]) {
                continue;
            }
            int s = ai_tool_feedback_name_score(req, nm);
            if (s >= 0 && (best_score < 0 || s < best_score)) {
                best_score = s;
                best = nm;
            }
        }
    }
    char buf[512];
    if (best) {
        snprintf(buf,
                 sizeof(buf),
                 "unknown tool: '%s' (did you mean '%s'? Re-invoke with a registered tool name)",
                 req,
                 best);
    } else {
        snprintf(buf, sizeof(buf), "unknown tool: '%s'", req);
    }
    return strdup(buf);
}

char*
ai_tool_feedback_unknown_tool_json(const char* tool_name)
{
    const char* names[AI_TOOL_MAX_TOOLS];
    size_t      name_count = 0;
    const ai_tool_t** all_tools = ai_tool_list_all(&name_count);
    if (name_count > AI_TOOL_MAX_TOOLS) {
        name_count = AI_TOOL_MAX_TOOLS;
    }
    size_t k = 0;
    if (all_tools) {
        for (size_t i = 0; i < name_count; i++) {
            if (all_tools[i] && all_tools[i]->name) {
                names[k++] = all_tools[i]->name;
            }
        }
    }
    char* msg = ai_tool_feedback_unknown_tool(tool_name, names, k);
    csilk_json_t* err = csilk_json_object();
    if (!err) {
        free(msg);
        return NULL;
    }
    csilk_json_add_string(err, "error", msg ? msg : "unknown tool");
    free(msg);
    size_t len = 0;
    char*  out = csilk_json_serialize(err, &len);
    csilk_json_free(err);
    return out;
}
