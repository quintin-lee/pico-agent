#include "services/ai/coding/subagent/coding_subagent_defs_priv.h"
#include "services/ai/coding/subagent/coding_subagent_shared.h"
#include "cli/config/coding_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

bool
coding_subagent_defs_priv_parse_md_file(const char*            path,
                                        const char*            source,
                                        bool                   workspace_restricted,
                                        coding_subagent_def_t* out)
{
    FILE* f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 65536) {
        fclose(f);
        return false;
    }
    size_t sz = (size_t)st.st_size;
    char*  buf = (char*)malloc(sz + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t rd = fread(buf, 1, sz, f);
    fclose(f);
    buf[rd] = '\0';

    memset(out, 0, sizeof(*out));
    snprintf(out->source, sizeof(out->source), "%s", source);
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->mode = AI_SANDBOX_READ_ONLY;
    out->has_mode = false;
    out->auto_invoke = true;
    out->max_turns = CODING_SUBAGENT_DEFAULT_MAX_TURNS;

    /* Default name from filename stem */
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    snprintf(out->name, sizeof(out->name), "%.63s", base);
    char* dot = strrchr(out->name, '.');
    if (dot && strcasecmp(dot, ".md") == 0) {
        *dot = '\0';
    }

    const char* body = buf;
    if (strncmp(buf, "---\n", 4) == 0 || strncmp(buf, "---\r\n", 5) == 0) {
        const char* fm_start = (buf[3] == '\r') ? buf + 5 : buf + 4;
        const char* p = fm_start;
        const char* fm_end = NULL;
        while (*p) {
            if ((strncmp(p, "---\n", 4) == 0 || strncmp(p, "---\r\n", 5) == 0 ||
                 strcmp(p, "---") == 0) &&
                (p == fm_start || p[-1] == '\n')) {
                fm_end = p;
                break;
            }
            p++;
        }
        if (fm_end) {
            size_t fm_len = (size_t)(fm_end - fm_start);
            char*  fm = (char*)malloc(fm_len + 1);
            if (fm) {
                memcpy(fm, fm_start, fm_len);
                fm[fm_len] = '\0';
                char* saveptr = NULL;
                int   active_list = 0; /* 1=tools, 2=disallowed_tools, 3=triggers */
                for (char* line = strtok_r(fm, "\n", &saveptr);
                     line;
                     line = strtok_r(NULL, "\n", &saveptr)) {
                    size_t ll = strlen(line);
                    if (ll > 0 && line[ll - 1] == '\r') {
                        line[ll - 1] = '\0';
                    }
                    char* tr = coding_sa_trim_inplace(line);
                    if (!tr[0] || tr[0] == '#') {
                        continue;
                    }
                    if (active_list > 0 && tr[0] == '-' && (tr[1] == ' ' || tr[1] == '\t')) {
                        char* item = coding_sa_trim_inplace(tr + 1);
                        if (active_list == 1) {
                            coding_sa_append_csv_token(out->tools, sizeof(out->tools), item);
                        } else if (active_list == 2) {
                            coding_sa_append_csv_token(
                                out->disallowed_tools, sizeof(out->disallowed_tools), item);
                        } else if (active_list == 3) {
                            coding_sa_append_csv_token(out->triggers, sizeof(out->triggers), item);
                        }
                        continue;
                    }
                    active_list = 0;
                    char* colon = strchr(tr, ':');
                    if (!colon) {
                        continue;
                    }
                    *colon = '\0';
                    char* key = coding_sa_trim_inplace(tr);
                    char* val = coding_sa_trim_inplace(colon + 1);
                    coding_sa_strip_quotes_inplace(val);
                    if (strcasecmp(key, "name") == 0 && val[0]) {
                        snprintf(out->name, sizeof(out->name), "%s", val);
                    } else if (strcasecmp(key, "description") == 0) {
                        snprintf(out->description, sizeof(out->description), "%s", val);
                    } else if (strcasecmp(key, "when_to_use") == 0 ||
                               strcasecmp(key, "when-to-use") == 0) {
                        snprintf(out->when_to_use, sizeof(out->when_to_use), "%s", val);
                    } else if (strcasecmp(key, "auto_invoke") == 0 ||
                               strcasecmp(key, "auto-invoke") == 0 ||
                               strcasecmp(key, "auto_delegate") == 0 ||
                               strcasecmp(key, "auto-delegate") == 0) {
                        if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 ||
                            strcasecmp(val, "no") == 0 || strcasecmp(val, "off") == 0) {
                            out->auto_invoke = false;
                        } else {
                            out->auto_invoke = true;
                        }
                    } else if (strcasecmp(key, "triggers") == 0) {
                        if (!val[0]) {
                            active_list = 3;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    coding_sa_append_csv_token(
                                        out->triggers, sizeof(out->triggers), tok);
                                }
                                free(tcopy);
                            }
                        }
                    } else if (strcasecmp(key, "mode") == 0 && val[0]) {
                        out->mode = ai_sandbox_mode_from_string(val);
                        out->has_mode = true;
                    } else if (strcasecmp(key, "model") == 0 && val[0]) {
                        snprintf(out->model, sizeof(out->model), "%s", val);
                    } else if ((strcasecmp(key, "reasoning_effort") == 0 ||
                                strcasecmp(key, "effort") == 0) &&
                               val[0]) {
                        snprintf(out->reasoning_effort, sizeof(out->reasoning_effort), "%s", val);
                    } else if (strcasecmp(key, "max_turns") == 0 && val[0]) {
                        int mt = atoi(val);
                        if (mt >= 1 && mt <= 30) {
                            out->max_turns = mt;
                        }
                    } else if (strcasecmp(key, "tools") == 0) {
                        if (!val[0]) {
                            active_list = 1;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    coding_sa_append_csv_token(out->tools, sizeof(out->tools), tok);
                                }
                                free(tcopy);
                            }
                        }
                    } else if (strcasecmp(key, "disallowed_tools") == 0 ||
                               strcasecmp(key, "disallowed-tools") == 0) {
                        if (!val[0]) {
                            active_list = 2;
                        } else {
                            char* tcopy = strdup(val);
                            if (tcopy) {
                                char* sp2 = NULL;
                                for (char* tok = strtok_r(tcopy, ",", &sp2);
                                     tok;
                                     tok = strtok_r(NULL, ",", &sp2)) {
                                    coding_sa_append_csv_token(out->disallowed_tools,
                                                               sizeof(out->disallowed_tools),
                                                               tok);
                                }
                                free(tcopy);
                            }
                        }
                    }
                }
                free(fm);
            }
            body = fm_end + 3;
            if (*body == '\r') {
                body++;
            }
            if (*body == '\n') {
                body++;
            }
        }
    }

    while (*body == '\n' || *body == '\r') {
        body++;
    }
    snprintf(out->system_prompt, sizeof(out->system_prompt), "%s", body);
    coding_sa_trim_inplace(out->system_prompt);
    if (!out->description[0]) {
        snprintf(out->description,
                 sizeof(out->description),
                 "Custom %s agent (%s)",
                 source,
                 ai_sandbox_mode_to_string(out->mode));
    }

    /* Security: untrusted workspace definitions cannot escalate to write mode */
    if (strcmp(source, "workspace") == 0 && workspace_restricted) {
        out->mode = AI_SANDBOX_READ_ONLY;
        out->has_mode = true;
    }

    free(buf);
    return coding_sa_is_valid_agent_name(out->name);
}

static void
json_array_or_str_to_csv(const csilk_json_t* node, char* out, size_t cap)
{
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (!node) {
        return;
    }
    if (csilk_json_is_string(node)) {
        const char* s = csilk_json_string_value(node);
        if (s) {
            snprintf(out, cap, "%s", s);
        }
        return;
    }
    if (csilk_json_is_array(node)) {
        size_t pos = 0;
        size_t n = csilk_json_array_size(node);
        for (size_t i = 0; i < n && pos + 2 < cap; i++) {
            const char* s = csilk_json_string_value(csilk_json_array_get(node, i));
            if (!s || !s[0]) {
                continue;
            }
            if (pos > 0) {
                out[pos++] = ',';
            }
            size_t take = strlen(s);
            if (take > cap - 1 - pos) {
                take = cap - 1 - pos;
            }
            memcpy(out + pos, s, take);
            pos += take;
            out[pos] = '\0';
        }
    }
}

void
coding_subagent_defs_priv_apply_json_overlay(const csilk_json_t*    doc,
                                             bool                   workspace_restricted,
                                             coding_subagent_def_t* out)
{
    if (!doc || !csilk_json_is_object(doc) || !out) {
        return;
    }
    const char* desc = csilk_json_get_string(doc, "description");
    if (desc && desc[0]) {
        snprintf(out->description, sizeof(out->description), "%s", desc);
    }
    const char* wtu = csilk_json_get_string(doc, "when_to_use");
    if (wtu && wtu[0]) {
        snprintf(out->when_to_use, sizeof(out->when_to_use), "%s", wtu);
    }
    if (csilk_json_get(doc, "triggers")) {
        out->triggers[0] = '\0';
        json_array_or_str_to_csv(csilk_json_get(doc, "triggers"), out->triggers, sizeof(out->triggers));
    }
    const csilk_json_t* ai_node = csilk_json_get(doc, "auto_invoke");
    if (ai_node && csilk_json_is_bool(ai_node)) {
        out->auto_invoke = csilk_json_bool_value(ai_node);
    }
    const char* sp = csilk_json_get_string(doc, "developer_instructions");
    if (!sp || !sp[0]) {
        sp = csilk_json_get_string(doc, "instructions");
    }
    if (!sp || !sp[0]) {
        sp = csilk_json_get_string(doc, "system_prompt");
    }
    if (sp && sp[0]) {
        snprintf(out->system_prompt, sizeof(out->system_prompt), "%s", sp);
    }
    const char* model = csilk_json_get_string(doc, "model");
    if (model && model[0]) {
        snprintf(out->model, sizeof(out->model), "%s", model);
    }
    const char* eff = csilk_json_get_string(doc, "model_reasoning_effort");
    if (!eff || !eff[0]) {
        eff = csilk_json_get_string(doc, "reasoning_effort");
    }
    if (eff && eff[0]) {
        snprintf(out->reasoning_effort, sizeof(out->reasoning_effort), "%s", eff);
    }
    const char* mode_s = csilk_json_get_string(doc, "sandbox_mode");
    if (!mode_s || !mode_s[0]) {
        mode_s = csilk_json_get_string(doc, "mode");
    }
    if (mode_s && mode_s[0]) {
        out->mode = ai_sandbox_mode_from_string(mode_s);
        out->has_mode = true;
    }
    const csilk_json_t* mt = csilk_json_get(doc, "max_turns");
    if (mt && csilk_json_is_number(mt)) {
        int v = (int)csilk_json_as_int64(mt, 0);
        if (v >= 1 && v <= 50) {
            out->max_turns = v;
        }
    }
    if (csilk_json_get(doc, "tools")) {
        out->tools[0] = '\0';
        json_array_or_str_to_csv(csilk_json_get(doc, "tools"), out->tools, sizeof(out->tools));
    }
    if (csilk_json_get(doc, "disallowed_tools")) {
        out->disallowed_tools[0] = '\0';
        json_array_or_str_to_csv(
            csilk_json_get(doc, "disallowed_tools"), out->disallowed_tools, sizeof(out->disallowed_tools));
    }
    if (workspace_restricted) {
        out->mode = AI_SANDBOX_READ_ONLY;
        out->has_mode = true;
    }
}

bool
coding_subagent_defs_priv_parse_json_obj(const csilk_json_t*    doc,
                                         const char*            default_name,
                                         const char*            path,
                                         const char*            source,
                                         bool                   workspace_restricted,
                                         coding_subagent_def_t* out)
{
    if (!doc || !csilk_json_is_object(doc) || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->source, sizeof(out->source), "%s", source ? source : "workspace");
    snprintf(out->path, sizeof(out->path), "%s", path ? path : "");
    out->auto_invoke = true;

    const char* name = csilk_json_get_string(doc, "name");
    if (name && name[0]) {
        snprintf(out->name, sizeof(out->name), "%s", name);
    } else if (default_name && default_name[0]) {
        snprintf(out->name, sizeof(out->name), "%s", default_name);
    }
    coding_subagent_defs_priv_apply_json_overlay(doc, workspace_restricted, out);
    return coding_sa_is_valid_agent_name(out->name);
}

bool
coding_subagent_defs_priv_parse_toml_file(const char*            path,
                                          const char*            source,
                                          bool                   workspace_restricted,
                                          coding_subagent_def_t* out)
{
    csilk_json_t* doc = pico_coding_toml_parse_file(path);
    if (!doc || !csilk_json_is_object(doc)) {
        csilk_json_free(doc);
        return false;
    }
    char        stem[64] = {0};
    const char* base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    size_t bl = strlen(base);
    if (bl > 5 && strcasecmp(base + bl - 5, ".toml") == 0) {
        bl -= 5;
    }
    if (bl >= sizeof(stem)) {
        bl = sizeof(stem) - 1;
    }
    memcpy(stem, base, bl);
    stem[bl] = '\0';

    bool ok = coding_subagent_defs_priv_parse_json_obj(
        doc, stem, path, source, workspace_restricted, out);
    csilk_json_free(doc);
    return ok;
}
