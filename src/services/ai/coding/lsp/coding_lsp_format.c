#include "services/ai/coding/lsp/coding_lsp_priv.h"
#include "services/ai/coding/sandbox/coding_sandbox.h"
#include "services/ai/coding/tools/coding_tools_diff.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool
is_ident_char(unsigned char ch)
{
    return isalnum(ch) || ch == '_' || ch == '$';
}

static size_t
utf8_bytes_to_utf16(const char* s, size_t nbytes)
{
    size_t u16 = 0;
    size_t i = 0;
    while (i < nbytes && s[i]) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i += 1; u16 += 1; }
        else if ((c & 0xE0) == 0xC0) { i += 2; u16 += 1; }
        else if ((c & 0xF0) == 0xE0) { i += 3; u16 += 1; }
        else { i += 4; u16 += 2; }
    }
    return u16;
}

static char*
read_line_at(const char* abs_path, int line_1based)
{
    if (!abs_path || line_1based < 1) return NULL;
    FILE* fp = fopen(abs_path, "rb");
    if (!fp) return NULL;
    char* line = NULL;
    size_t cap = 0;
    ssize_t len = 0;
    int cur = 0;
    while ((len = getline(&line, &cap, fp)) >= 0) {
        if (++cur == line_1based) {
            fclose(fp);
            return line;
        }
    }
    free(line);
    fclose(fp);
    return NULL;
}

int
coding_lsp_resolve_utf16_col(const char* abs_path, int line_1based, int col_1based,
                             const char* symbol, int* out_col_0based_utf16)
{
    if (!out_col_0based_utf16) return -1;
    *out_col_0based_utf16 = col_1based > 0 ? col_1based - 1 : 0;
    if (!abs_path || line_1based < 1) return 0;
    char* line = read_line_at(abs_path, line_1based);
    if (!line) return 0;
    size_t llen = strlen(line);
    while (llen > 0 && (line[llen - 1] == '\n' || line[llen - 1] == '\r')) line[--llen] = '\0';

    if (symbol && symbol[0] && col_1based <= 0) {
        size_t slen = strlen(symbol);
        const char* found = NULL;
        for (const char* p = line; (p = strstr(p, symbol)) != NULL; p++) {
            bool left_ok = (p == line) || !is_ident_char((unsigned char)p[-1]);
            bool right_ok = !p[slen] || !is_ident_char((unsigned char)p[slen]);
            if (left_ok && right_ok) { found = p; break; }
        }
        if (!found) found = strstr(line, symbol);
        if (found) *out_col_0based_utf16 = (int)utf8_bytes_to_utf16(line, (size_t)(found - line));
    } else if (col_1based > 1) {
        size_t cp = 0, byte_pos = 0, target = (size_t)(col_1based - 1);
        while (byte_pos < llen && cp < target) {
            unsigned char c = (unsigned char)line[byte_pos];
            if (c < 0x80) byte_pos += 1;
            else if ((c & 0xE0) == 0xC0) byte_pos += 2;
            else if ((c & 0xF0) == 0xE0) byte_pos += 3;
            else byte_pos += 4;
            cp++;
        }
        if (byte_pos > llen) byte_pos = llen;
        *out_col_0based_utf16 = (int)utf8_bytes_to_utf16(line, byte_pos);
    }
    free(line);
    return 0;
}

int
coding_lsp_count_file_lines(const char* abs_path)
{
    FILE* fp = fopen(abs_path, "rb");
    if (!fp) return 0;
    int lines = 0;
    char buf[4096];
    size_t n = 0;
    int last = '\n';
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        for (size_t i = 0; i < n; i++) {
            if (buf[i] == '\n') lines++;
        }
        last = (unsigned char)buf[n - 1];
    }
    if (last != '\n') lines++;
    fclose(fp);
    return lines;
}

const char*
coding_lsp_symbol_kind_name(int kind)
{
    static const char* const k_names[] = {
        "symbol", "file", "module", "namespace", "package", "class",
        "method", "property", "field", "constructor", "enum", "interface",
        "function", "variable", "constant", "string", "number", "boolean",
        "array", "object", "key", "null", "enum_member", "struct",
        "event", "operator", "type_param"
    };
    if (kind >= 1 && kind <= 26) return k_names[kind];
    return "symbol";
}

const char*
coding_lsp_severity_name(int sev)
{
    switch (sev) {
        case 1: return "error";
        case 2: return "warning";
        case 3: return "info";
        case 4: return "hint";
        default: return "info";
    }
}

char*
coding_lsp_read_snippet(const char* abs_path, int line_1based)
{
    if (!abs_path || line_1based < 1) return NULL;
    FILE* fp = fopen(abs_path, "rb");
    if (!fp) return NULL;
    int lo = line_1based > 1 ? line_1based - 1 : 1;
    int hi = line_1based + 1;
    char* out = (char*)calloc(1, 1024);
    if (!out) { fclose(fp); return NULL; }
    size_t pos = 0;
    char* line = NULL;
    size_t cap = 0;
    ssize_t len = 0;
    int cur = 0;
    while ((len = getline(&line, &cap, fp)) >= 0) {
        cur++;
        if (cur < lo) continue;
        if (cur > hi) break;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len > 240) line[240] = '\0';
        int w = snprintf(out + pos, 1024 - pos, "%s%d: %s", pos ? "\n" : "", cur, line);
        if (w <= 0 || pos + (size_t)w >= 1024) break;
        pos += (size_t)w;
    }
    free(line);
    fclose(fp);
    if (pos == 0) { free(out); return NULL; }
    return out;
}

static const char*
display_path(const char* ws_root, const char* abs_path, bool* out_ext)
{
    if (out_ext) *out_ext = false;
    if (!ws_root || !abs_path) return abs_path ? abs_path : "";
    if (!coding_path_is_within(ws_root, abs_path)) {
        if (out_ext) *out_ext = true;
        return abs_path;
    }
    return make_relative_display(ws_root, abs_path);
}

static csilk_json_t*
format_one_location(const char* ws_root, const csilk_json_t* loc, bool include_snippet)
{
    const char* uri = csilk_json_get_string(loc, "uri");
    const csilk_json_t* range = csilk_json_get(loc, "range");
    if (!uri) {
        uri = csilk_json_get_string(loc, "targetUri");
        range = csilk_json_get(loc, "targetSelectionRange");
        if (!range) range = csilk_json_get(loc, "targetRange");
    }
    if (!uri || !range) return NULL;
    char path[PATH_MAX];
    if (coding_lsp_uri_to_path(uri, path, sizeof(path)) != 0) return NULL;
    const csilk_json_t* st = csilk_json_get(range, "start");
    const csilk_json_t* en = csilk_json_get(range, "end");
    int line = (int)csilk_json_as_int64(csilk_json_get(st, "line"), 0) + 1;
    int col = (int)csilk_json_as_int64(csilk_json_get(st, "character"), 0) + 1;
    int end_line = (int)csilk_json_as_int64(csilk_json_get(en, "line"), line - 1) + 1;
    bool external = false;
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "path", display_path(ws_root, path, &external));
    csilk_json_add_int(o, "line", line);
    csilk_json_add_int(o, "col", col);
    csilk_json_add_int(o, "end_line", end_line);
    if (external) csilk_json_add_bool(o, "external", true);
    if (include_snippet) {
        char* sn = coding_lsp_read_snippet(path, line);
        if (sn) { csilk_json_add_string(o, "snippet", sn); free(sn); }
    }
    return o;
}

csilk_json_t*
coding_lsp_format_locations(const char* ws_root, const csilk_json_t* result, bool include_snippet)
{
    csilk_json_t* out = csilk_json_array();
    if (!result || csilk_json_is_null(result)) return out;
    if (csilk_json_is_array(result)) {
        size_t n = csilk_json_array_size(result);
        for (size_t i = 0; i < n; i++) {
            csilk_json_t* o = format_one_location(ws_root, csilk_json_array_get(result, i), include_snippet);
            if (o) csilk_json_array_append(out, o);
        }
    } else if (csilk_json_is_object(result)) {
        csilk_json_t* o = format_one_location(ws_root, result, include_snippet);
        if (o) csilk_json_array_append(out, o);
    }
    return out;
}

csilk_json_t*
coding_lsp_format_references(const char* ws_root, const csilk_json_t* result,
                             int offset, int max_results, bool* out_truncated,
                             int* out_total, char* spill_path, size_t spill_cap)
{
    csilk_json_t* all = coding_lsp_format_locations(ws_root, result, false);
    size_t n = csilk_json_array_size(all);
    csilk_json_t* dedup = csilk_json_array();
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* cur = csilk_json_array_get(all, i);
        const char* cp = csilk_json_get_string(cur, "path");
        int64_t cl = csilk_json_as_int64(csilk_json_get(cur, "line"), 0);
        int64_t cc = csilk_json_as_int64(csilk_json_get(cur, "col"), 0);
        bool dup = false;
        size_t dn = csilk_json_array_size(dedup);
        for (size_t j = 0; j < dn; j++) {
            const csilk_json_t* prev = csilk_json_array_get(dedup, j);
            if (cp && strcmp(cp, csilk_json_get_string(prev, "path") ? csilk_json_get_string(prev, "path") : "") == 0 &&
                cl == csilk_json_as_int64(csilk_json_get(prev, "line"), -1) &&
                cc == csilk_json_as_int64(csilk_json_get(prev, "col"), -1)) {
                dup = true;
                break;
            }
        }
        if (!dup) csilk_json_array_append(dedup, csilk_json_copy(cur));
    }
    csilk_json_free(all);

    size_t total = csilk_json_array_size(dedup);
    if (out_total) *out_total = (int)total;
    if (offset < 0) offset = 0;
    bool truncated = ((size_t)offset + (size_t)max_results < total);
    if (out_truncated) *out_truncated = truncated;

    csilk_json_t* page = csilk_json_array();
    for (size_t i = (size_t)offset; i < total && (int)csilk_json_array_size(page) < max_results; i++) {
        csilk_json_array_append(page, csilk_json_copy(csilk_json_array_get(dedup, i)));
    }
    if (truncated && spill_path && spill_cap >= 32) {
        snprintf(spill_path, spill_cap, "/tmp/pico-agent-lsp-XXXXXX");
        int fd = mkstemp(spill_path);
        if (fd >= 0) {
            FILE* fp = fdopen(fd, "wb");
            if (fp) {
                for (size_t i = 0; i < total; i++) {
                    const csilk_json_t* it = csilk_json_array_get(dedup, i);
                    fprintf(fp, "%s:%lld:%lld\n",
                            csilk_json_get_string(it, "path") ? csilk_json_get_string(it, "path") : "",
                            (long long)csilk_json_as_int64(csilk_json_get(it, "line"), 0),
                            (long long)csilk_json_as_int64(csilk_json_get(it, "col"), 0));
                }
                fclose(fp);
            } else {
                close(fd);
                unlink(spill_path);
                spill_path[0] = '\0';
            }
        } else {
            spill_path[0] = '\0';
        }
    }
    csilk_json_free(dedup);
    return page;
}

static void
append_hover_item(char* dst, size_t cap, size_t* pos, const csilk_json_t* node)
{
    if (!node || *pos + 4 >= cap) return;
    const char* txt = NULL;
    if (csilk_json_is_string(node)) txt = csilk_json_string_value(node);
    else if (csilk_json_is_object(node)) txt = csilk_json_get_string(node, "value");
    if (!txt || !txt[0]) return;
    int w = snprintf(dst + *pos, cap - *pos, "%s%s", *pos ? "\n\n" : "", txt);
    if (w > 0) *pos = (*pos + (size_t)w < cap) ? *pos + (size_t)w : cap - 1;
}

char*
coding_lsp_extract_hover_text(const csilk_json_t* result)
{
    if (!result || !csilk_json_is_object(result)) return NULL;
    const csilk_json_t* contents = csilk_json_get(result, "contents");
    if (!contents) return NULL;
    char* buf = (char*)calloc(1, 4096);
    if (!buf) return NULL;
    size_t pos = 0;
    if (csilk_json_is_array(contents)) {
        size_t n = csilk_json_array_size(contents);
        for (size_t i = 0; i < n; i++) append_hover_item(buf, 4096, &pos, csilk_json_array_get(contents, i));
    } else {
        append_hover_item(buf, 4096, &pos, contents);
    }
    if (pos == 0) { free(buf); return NULL; }
    return buf;
}

static void
flatten_doc_sym_node(const csilk_json_t* node, const char* container, int max_symbols,
                     csilk_json_t* out, bool* out_truncated)
{
    if (!node || !csilk_json_is_object(node)) return;
    if ((int)csilk_json_array_size(out) >= max_symbols) {
        if (out_truncated) *out_truncated = true;
        return;
    }
    const char* name = csilk_json_get_string(node, "name");
    int kind = (int)csilk_json_as_int64(csilk_json_get(node, "kind"), 0);
    const csilk_json_t* range = csilk_json_get(node, "range");
    if (!range) {
        const csilk_json_t* loc = csilk_json_get(node, "location");
        range = loc ? csilk_json_get(loc, "range") : NULL;
    }
    int sl = 1, el = 1;
    if (range) {
        sl = (int)csilk_json_as_int64(csilk_json_get(csilk_json_get(range, "start"), "line"), 0) + 1;
        el = (int)csilk_json_as_int64(csilk_json_get(csilk_json_get(range, "end"), "line"), sl - 1) + 1;
    }
    const char* cont = container ? container : csilk_json_get_string(node, "containerName");
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_string(o, "kind", coding_lsp_symbol_kind_name(kind));
    csilk_json_add_string(o, "name", name ? name : "");
    csilk_json_add_int(o, "start_line", sl);
    csilk_json_add_int(o, "end_line", el > sl ? el : sl);
    if (cont && cont[0]) csilk_json_add_string(o, "container", cont);
    csilk_json_array_append(out, o);

    const csilk_json_t* kids = csilk_json_get_array(node, "children");
    if (kids && csilk_json_is_array(kids)) {
        size_t n = csilk_json_array_size(kids);
        for (size_t i = 0; i < n; i++) {
            flatten_doc_sym_node(csilk_json_array_get(kids, i), name, max_symbols, out, out_truncated);
        }
    }
}

void
coding_lsp_flatten_doc_symbols(const csilk_json_t* arr, int max_symbols,
                               csilk_json_t* out, bool* out_truncated)
{
    if (!arr || !csilk_json_is_array(arr)) return;
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n; i++) {
        flatten_doc_sym_node(csilk_json_array_get(arr, i), NULL, max_symbols, out, out_truncated);
    }
}

csilk_json_t*
coding_lsp_format_ws_symbols(const char* ws_root, const csilk_json_t* result,
                             int offset, int max_results, bool* out_truncated, int* out_total)
{
    csilk_json_t* page = csilk_json_array();
    if (!result || !csilk_json_is_array(result)) {
        if (out_total) *out_total = 0;
        if (out_truncated) *out_truncated = false;
        return page;
    }
    size_t total = csilk_json_array_size(result);
    if (out_total) *out_total = (int)total;
    if (offset < 0) offset = 0;
    if (out_truncated) *out_truncated = ((size_t)offset + (size_t)max_results < total);
    for (size_t i = (size_t)offset; i < total && (int)csilk_json_array_size(page) < max_results; i++) {
        const csilk_json_t* s = csilk_json_array_get(result, i);
        const csilk_json_t* loc = csilk_json_get(s, "location");
        const char* uri = loc ? csilk_json_get_string(loc, "uri") : NULL;
        char path[PATH_MAX] = {0};
        if (uri) (void)coding_lsp_uri_to_path(uri, path, sizeof(path));
        int sl = (int)csilk_json_as_int64(
            csilk_json_get(csilk_json_get(loc ? csilk_json_get(loc, "range") : NULL, "start"), "line"), 0) + 1;
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", csilk_json_get_string(s, "name") ? csilk_json_get_string(s, "name") : "");
        csilk_json_add_string(o, "kind", coding_lsp_symbol_kind_name((int)csilk_json_as_int64(csilk_json_get(s, "kind"), 0)));
        if (path[0]) csilk_json_add_string(o, "path", display_path(ws_root, path, NULL));
        csilk_json_add_int(o, "line", sl);
        const char* cont = csilk_json_get_string(s, "containerName");
        if (cont && cont[0]) csilk_json_add_string(o, "container", cont);
        csilk_json_array_append(page, o);
    }
    return page;
}

csilk_json_t*
coding_lsp_format_diagnostics_arr(const char* ws_root, const char* uri,
                                  const csilk_json_t* lsp_diags, int max_items)
{
    csilk_json_t* out = csilk_json_array();
    if (!lsp_diags || !csilk_json_is_array(lsp_diags)) return out;
    char path[PATH_MAX] = {0};
    if (uri) (void)coding_lsp_uri_to_path(uri, path, sizeof(path));
    const char* disp = path[0] ? display_path(ws_root, path, NULL) : "";
    size_t n = csilk_json_array_size(lsp_diags);
    for (int sev_pass = 0; sev_pass < 2 && (int)csilk_json_array_size(out) < max_items; sev_pass++) {
        for (size_t i = 0; i < n && (int)csilk_json_array_size(out) < max_items; i++) {
            const csilk_json_t* d = csilk_json_array_get(lsp_diags, i);
            int sev = (int)csilk_json_as_int64(csilk_json_get(d, "severity"), 3);
            if ((sev_pass == 0 && sev != 1) || (sev_pass == 1 && sev == 1)) continue;
            const csilk_json_t* st = csilk_json_get(csilk_json_get(d, "range"), "start");
            csilk_json_t* o = csilk_json_object();
            csilk_json_add_string(o, "path", disp);
            csilk_json_add_int(o, "line", (int)csilk_json_as_int64(csilk_json_get(st, "line"), 0) + 1);
            csilk_json_add_int(o, "col", (int)csilk_json_as_int64(csilk_json_get(st, "character"), 0) + 1);
            csilk_json_add_string(o, "severity", coding_lsp_severity_name(sev));
            const char* msg = csilk_json_get_string(d, "message");
            csilk_json_add_string(o, "message", msg ? msg : "");
            const csilk_json_t* code = csilk_json_get(d, "code");
            if (code && csilk_json_is_string(code)) csilk_json_add_string(o, "code", csilk_json_string_value(code));
            else if (code && csilk_json_is_number(code)) csilk_json_add_int(o, "code", csilk_json_as_int64(code, 0));
            csilk_json_array_append(out, o);
        }
    }
    return out;
}

csilk_json_t*
coding_lsp_format_call_hierarchy(const char* ws_root, const csilk_json_t* calls,
                                 bool outgoing, int max_results)
{
    csilk_json_t* out = csilk_json_array();
    if (!calls || !csilk_json_is_array(calls)) return out;
    size_t n = csilk_json_array_size(calls);
    for (size_t i = 0; i < n && (int)csilk_json_array_size(out) < max_results; i++) {
        const csilk_json_t* c = csilk_json_array_get(calls, i);
        const csilk_json_t* item = csilk_json_get(c, outgoing ? "to" : "from");
        if (!item) continue;
        const char* uri = csilk_json_get_string(item, "uri");
        char path[PATH_MAX] = {0};
        if (uri) (void)coding_lsp_uri_to_path(uri, path, sizeof(path));
        const csilk_json_t* sr = csilk_json_get(item, "selectionRange");
        if (!sr) sr = csilk_json_get(item, "range");
        int line = (int)csilk_json_as_int64(csilk_json_get(csilk_json_get(sr, "start"), "line"), 0) + 1;
        csilk_json_t* o = csilk_json_object();
        csilk_json_add_string(o, "name", csilk_json_get_string(item, "name") ? csilk_json_get_string(item, "name") : "");
        csilk_json_add_string(o, "kind", coding_lsp_symbol_kind_name((int)csilk_json_as_int64(csilk_json_get(item, "kind"), 0)));
        if (path[0]) csilk_json_add_string(o, "path", display_path(ws_root, path, NULL));
        csilk_json_add_int(o, "line", line);
        const csilk_json_t* fr = csilk_json_get_array(c, "fromRanges");
        if (fr && csilk_json_is_array(fr)) {
            csilk_json_t* sites = csilk_json_array();
            size_t fn = csilk_json_array_size(fr);
            for (size_t j = 0; j < fn && j < 8; j++) {
                int sl = (int)csilk_json_as_int64(csilk_json_get(csilk_json_get(csilk_json_array_get(fr, j), "start"), "line"), 0) + 1;
                csilk_json_array_append(sites, csilk_json_int(sl));
            }
            csilk_json_add_array(o, "call_sites", sites);
        }
        csilk_json_array_append(out, o);
    }
    return out;
}

csilk_json_t*
coding_lsp_unavailable(const char* action, const char* lang, const char* reason)
{
    csilk_json_t* o = csilk_json_object();
    csilk_json_add_bool(o, "available", false);
    if (action && action[0]) csilk_json_add_string(o, "action", action);
    if (lang && lang[0]) csilk_json_add_string(o, "language", lang);
    csilk_json_add_string(o, "reason", reason ? reason : "lsp unavailable");
    csilk_json_add_string(o, "fallback", "use file_outline or search_files");
    return o;
}
