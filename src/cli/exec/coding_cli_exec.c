#include "cli/app_server/app_server_priv.h"
#include "cli/exec/coding_cli_priv.h"
#include "cli/config/coding_config.h"
#include "cli/session/coding_session.h"
#include "cli/tui/coding_tui.h"

#include "application/ai/config_provider.h"
#include "services/ai/coding/context/coding_bg_proc.h"
#include "services/ai/coding/compact/coding_compact.h"
#include "services/ai/coding/context/coding_context.h"
#include "services/ai/coding/hooks/coding_hooks.h"
#include "services/ai/coding/context/coding_image.h"
#include "services/ai/coding/mcp/coding_local_mcp.h"
#include "services/ai/coding/context/coding_prompts.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/context/coding_skills.h"
#include "services/ai/coding/subagent/coding_subagent.h"
#include "services/ai/coding/context/coding_types.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include "services/ai/model/vision.h"
#include "services/ai/policy/permission.h"
#include "services/ai/runtime/loop.h"
#include "services/ai/tools/registry.h"
#include "services/ai/tools/web_search_tool.h"
#include "services/ai/ai_tools.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <math.h>

static bool
json_type_matches(const csilk_json_t* val, const char* type_name)
{
    if (!val || !type_name) {
        return false;
    }
    if (strcmp(type_name, "object") == 0) {
        return csilk_json_is_object(val);
    }
    if (strcmp(type_name, "array") == 0) {
        return csilk_json_is_array(val);
    }
    if (strcmp(type_name, "string") == 0) {
        return csilk_json_is_string(val);
    }
    if (strcmp(type_name, "number") == 0) {
        return csilk_json_is_number(val);
    }
    if (strcmp(type_name, "integer") == 0) {
        if (!csilk_json_is_number(val)) {
            return false;
        }
        double d = csilk_json_number_value(val);
        return isfinite(d) && floor(d) == d;
    }
    if (strcmp(type_name, "boolean") == 0) {
        return csilk_json_is_bool(val);
    }
    if (strcmp(type_name, "null") == 0) {
        return csilk_json_is_null(val);
    }
    return true;
}

static bool
validate_json_node(const csilk_json_t* val,
                   const csilk_json_t* schema,
                   const char*         path,
                   int                 depth,
                   char*               err_buf,
                   size_t              err_cap)
{
    if (!schema || !csilk_json_is_object(schema)) {
        return true;
    }
    if (depth > 32) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "%s: schema nesting depth exceeded", path);
        }
        return false;
    }

    const csilk_json_t* type_node = csilk_json_get(schema, "type");
    if (type_node) {
        bool ok = false;
        if (csilk_json_is_string(type_node)) {
            ok = json_type_matches(val, csilk_json_string_value(type_node));
        } else if (csilk_json_is_array(type_node)) {
            size_t tn = csilk_json_array_size(type_node);
            for (size_t i = 0; i < tn; i++) {
                const char* t = csilk_json_string_value(csilk_json_array_get(type_node, i));
                if (t && json_type_matches(val, t)) {
                    ok = true;
                    break;
                }
            }
        }
        if (!ok) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: value does not match expected type", path);
            }
            return false;
        }
    }

    const csilk_json_t* enum_node = csilk_json_get_array(schema, "enum");
    if (enum_node && csilk_json_is_array(enum_node)) {
        char*  vser = csilk_json_serialize(val, NULL);
        bool   matched = false;
        size_t en = csilk_json_array_size(enum_node);
        for (size_t i = 0; i < en; i++) {
            const csilk_json_t* cand = csilk_json_array_get(enum_node, i);
            char*               cser = cand ? csilk_json_serialize(cand, NULL) : NULL;
            if (vser && cser && strcmp(vser, cser) == 0) {
                matched = true;
                free(cser);
                break;
            }
            free(cser);
        }
        free(vser);
        if (!matched) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: value is not in enum", path);
            }
            return false;
        }
    }

    if (csilk_json_is_string(val)) {
        const char*         s = csilk_json_string_value(val);
        size_t              slen = s ? strlen(s) : 0;
        const csilk_json_t* minl = csilk_json_get(schema, "minLength");
        const csilk_json_t* maxl = csilk_json_get(schema, "maxLength");
        if (minl && csilk_json_is_number(minl) && (double)slen < csilk_json_number_value(minl)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: string shorter than minLength", path);
            }
            return false;
        }
        if (maxl && csilk_json_is_number(maxl) && (double)slen > csilk_json_number_value(maxl)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: string longer than maxLength", path);
            }
            return false;
        }
    }

    if (csilk_json_is_number(val)) {
        double              d = csilk_json_number_value(val);
        const csilk_json_t* minv = csilk_json_get(schema, "minimum");
        const csilk_json_t* maxv = csilk_json_get(schema, "maximum");
        if (minv && csilk_json_is_number(minv) && d < csilk_json_number_value(minv)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: number less than minimum", path);
            }
            return false;
        }
        if (maxv && csilk_json_is_number(maxv) && d > csilk_json_number_value(maxv)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: number greater than maximum", path);
            }
            return false;
        }
    }

    if (csilk_json_is_array(val)) {
        size_t              an = csilk_json_array_size(val);
        const csilk_json_t* mini = csilk_json_get(schema, "minItems");
        const csilk_json_t* maxi = csilk_json_get(schema, "maxItems");
        if (mini && csilk_json_is_number(mini) && (double)an < csilk_json_number_value(mini)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: array has fewer items than minItems", path);
            }
            return false;
        }
        if (maxi && csilk_json_is_number(maxi) && (double)an > csilk_json_number_value(maxi)) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "%s: array has more items than maxItems", path);
            }
            return false;
        }
        const csilk_json_t* item_schema = csilk_json_get_object(schema, "items");
        if (item_schema) {
            for (size_t i = 0; i < an; i++) {
                char child_path[256];
                snprintf(child_path, sizeof(child_path), "%s[%zu]", path, i);
                if (!validate_json_node(csilk_json_array_get(val, i),
                                        item_schema,
                                        child_path,
                                        depth + 1,
                                        err_buf,
                                        err_cap)) {
                    return false;
                }
            }
        }
    }

    if (csilk_json_is_object(val)) {
        const csilk_json_t* req = csilk_json_get_array(schema, "required");
        if (req && csilk_json_is_array(req)) {
            size_t rn = csilk_json_array_size(req);
            for (size_t i = 0; i < rn; i++) {
                const char* rkey = csilk_json_string_value(csilk_json_array_get(req, i));
                if (rkey && rkey[0] && csilk_json_get(val, rkey) == NULL) {
                    if (err_buf && err_cap > 0) {
                        snprintf(err_buf, err_cap, "%s: missing required property '%s'", path, rkey);
                    }
                    return false;
                }
            }
        }
        const csilk_json_t* props = csilk_json_get_object(schema, "properties");
        const csilk_json_t* add_prop = csilk_json_get(schema, "additionalProperties");
        bool                forbid_extra = (add_prop && csilk_json_is_bool(add_prop) &&
                                            !csilk_json_bool_value(add_prop));
        size_t              vn = csilk_json_object_size(val);
        for (size_t i = 0; i < vn; i++) {
            const char*         k = csilk_json_object_key(val, i);
            const csilk_json_t* v = csilk_json_object_val(val, i);
            if (!k) {
                continue;
            }
            const csilk_json_t* sub_schema = props ? csilk_json_get_object(props, k) : NULL;
            if (!sub_schema) {
                if (forbid_extra) {
                    if (err_buf && err_cap > 0) {
                        snprintf(err_buf, err_cap, "%s: unexpected property '%s'", path, k);
                    }
                    return false;
                }
                continue;
            }
            char child_path[256];
            snprintf(child_path, sizeof(child_path), "%s.%s", path, k);
            if (!validate_json_node(v, sub_schema, child_path, depth + 1, err_buf, err_cap)) {
                return false;
            }
        }
    }
    return true;
}

bool
pico_cli_validate_json_schema(const char*         text,
                              const csilk_json_t* schema,
                              char*               err_buf,
                              size_t              err_cap)
{
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!text || !text[0]) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "empty output");
        }
        return false;
    }
    const char* p = text;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    char* trimmed = NULL;
    if (strncmp(p, "```", 3) == 0) {
        const char* nl = strchr(p, '\n');
        if (nl) {
            const char* start = nl + 1;
            const char* end = strstr(start, "```");
            if (end && end > start) {
                size_t len = (size_t)(end - start);
                trimmed = (char*)malloc(len + 1);
                if (trimmed) {
                    memcpy(trimmed, start, len);
                    trimmed[len] = '\0';
                    p = trimmed;
                }
            }
        }
    }
    csilk_json_t* parsed = csilk_json_parse(p);
    free(trimmed);
    if (!parsed) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "output is not valid JSON");
        }
        return false;
    }
    bool ok = validate_json_node(parsed, schema, "$", 0, err_buf, err_cap);
    csilk_json_free(parsed);
    return ok;
}

