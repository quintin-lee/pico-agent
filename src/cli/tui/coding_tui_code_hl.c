#include "cli/tui/coding_tui_priv.h"

#include <ctype.h>
#include <string.h>

typedef struct {
    bool hash_comment;
    bool slash_comment;
    bool dash_comment;
    bool html_comment;
    bool preproc;
    bool json;
    bool diff;
} code_lang_flags_t;

static void
code_lang_flags(const char* lang, code_lang_flags_t* f)
{
    memset(f, 0, sizeof(*f));
    if (!lang) return;
    f->hash_comment = strcmp(lang, "python") == 0 || strcmp(lang, "bash") == 0 ||
                      strcmp(lang, "fish") == 0 || strcmp(lang, "powershell") == 0 ||
                      strcmp(lang, "yaml") == 0 || strcmp(lang, "toml") == 0 ||
                      strcmp(lang, "ini") == 0 || strcmp(lang, "ruby") == 0 ||
                      strcmp(lang, "perl") == 0 || strcmp(lang, "r") == 0 ||
                      strcmp(lang, "makefile") == 0 || strcmp(lang, "cmake") == 0 ||
                      strcmp(lang, "dockerfile") == 0 || strcmp(lang, "nginx") == 0 ||
                      strcmp(lang, "awk") == 0 || strcmp(lang, "shell") == 0;
    f->slash_comment = strcmp(lang, "c") == 0 || strcmp(lang, "cpp") == 0 ||
                       strcmp(lang, "objective-c") == 0 || strcmp(lang, "java") == 0 ||
                       strcmp(lang, "javascript") == 0 || strcmp(lang, "typescript") == 0 ||
                       strcmp(lang, "go") == 0 || strcmp(lang, "rust") == 0 ||
                       strcmp(lang, "csharp") == 0 || strcmp(lang, "kotlin") == 0 ||
                       strcmp(lang, "swift") == 0 || strcmp(lang, "php") == 0 ||
                       strcmp(lang, "scala") == 0 || strcmp(lang, "dart") == 0 ||
                       strcmp(lang, "css") == 0 || strcmp(lang, "scss") == 0 ||
                       strcmp(lang, "less") == 0 || strcmp(lang, "json") == 0;
    f->dash_comment = strcmp(lang, "sql") == 0 || strcmp(lang, "lua") == 0 ||
                      strcmp(lang, "haskell") == 0;
    f->html_comment = strcmp(lang, "html") == 0 || strcmp(lang, "xml") == 0 ||
                      strcmp(lang, "svg") == 0 || strcmp(lang, "vue") == 0;
    f->preproc = strcmp(lang, "c") == 0 || strcmp(lang, "cpp") == 0 ||
                 strcmp(lang, "objective-c") == 0;
    f->json = strcmp(lang, "json") == 0;
    f->diff = strcmp(lang, "diff") == 0;
}

static bool
code_is_keyword(const char* w, size_t len)
{
    static const char* const k_kw[] = {
        "if", "else", "elif", "for", "while", "do", "switch", "case", "default",
        "break", "continue", "return", "goto", "struct", "union", "enum", "typedef",
        "sizeof", "const", "static", "extern", "inline", "volatile", "register",
        "restrict", "void", "char", "short", "int", "long", "float", "double",
        "signed", "unsigned", "bool", "_Bool", "size_t", "ssize_t", "uint8_t",
        "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t",
        "uintptr_t", "ptrdiff_t", "true", "false", "NULL", "nullptr", "null", "nil",
        "undefined", "None", "True", "False", "fn", "let", "mut", "pub", "use",
        "mod", "impl", "trait", "match", "where", "crate", "unsafe", "dyn", "ref",
        "move", "self", "Self", "super", "as", "def", "class", "import", "from",
        "with", "try", "except", "finally", "raise", "yield", "lambda", "pass",
        "del", "assert", "global", "nonlocal", "in", "is", "and", "or", "not",
        "async", "await", "function", "var", "new", "this", "typeof", "instanceof",
        "export", "extends", "implements", "interface", "package", "private",
        "protected", "public", "abstract", "final", "override", "synchronized",
        "throws", "throw", "func", "go", "defer", "chan", "select", "range", "map",
        "make", "type", "namespace", "using", "template", "typename", "concept",
        "constexpr", "noexcept", "auto", "decltype", "String", "Object", "List",
        "Map", "Set", "Vec", "Option", "Result", "boolean", "string", "number",
        "any", "unknown", "never", "readonly", "echo", "fi", "then", "done", "esac",
        "local", "source", "alias", "until", "SELECT", "FROM", "WHERE", "INSERT",
        "INTO", "UPDATE", "DELETE", "JOIN", "LEFT", "RIGHT", "INNER", "OUTER", "ON",
        "GROUP", "BY", "ORDER", "HAVING", "LIMIT", "OFFSET", "CREATE", "TABLE",
        "DROP", "ALTER", "AS", "AND", "OR", "NOT", "NULL", "IS", "IN", "LIKE",
        "VALUES", "SET", "DISTINCT", "UNION", "CASE", "WHEN", "THEN", "ELSE", "END",
        "select", "from", "where", "insert", "into", "update", "delete", "join",
        "group", "order", "limit", "create", "table", "drop", "alter", "values",
        NULL,
    };
    for (int i = 0; k_kw[i]; i++) {
        if (strlen(k_kw[i]) == len && strncmp(w, k_kw[i], len) == 0) {
            return true;
        }
    }
    return false;
}

static void
code_emit(sbuf_t* out, const char* color, const char* s, size_t n)
{
    if (n == 0) return;
    if (color && color[0]) sb_append(out, color);
    sb_append_n(out, s, n);
    sb_append(out, ANSI_RESET);
}

static bool
code_is_id_start(unsigned char c)
{
    return isalpha(c) || c == '_' || c == '$';
}

static bool
code_is_id_char(unsigned char c)
{
    return isalnum(c) || c == '_' || c == '$';
}

static void
code_highlight_diff(const char* s, size_t len, sbuf_t* out, const tui_theme_t* th)
{
    const char* color = th->code_plain;
    if ((len >= 3 && strncmp(s, "+++", 3) == 0) || (len >= 3 && strncmp(s, "---", 3) == 0) ||
        (len >= 5 && strncmp(s, "diff ", 5) == 0) || (len >= 6 && strncmp(s, "index ", 6) == 0)) {
        color = th->muted;
    } else if (len >= 2 && s[0] == '@' && s[1] == '@') {
        color = th->accent_bold;
    } else if (len >= 1 && s[0] == '+') {
        color = th->success;
    } else if (len >= 1 && s[0] == '-') {
        color = th->error;
    }
    code_emit(out, color, s, len);
}

void
tui_code_format_line(const char* line, size_t len, const char* lang, sbuf_t* out,
                     const tui_theme_t* th)
{
    sbuf_t clean = {0};
    tui_sanitize_plain(line ? line : "", line ? len : 0, &clean, false);
    const char* s = clean.data ? clean.data : "";
    size_t      slen = clean.len;
    code_lang_flags_t f;
    code_lang_flags(lang, &f);
    if (f.diff) {
        code_highlight_diff(s, slen, out, th);
        sb_free(&clean);
        return;
    }
    size_t i = 0;
    while (i < slen) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t') {
            size_t st = i;
            while (i < slen && (s[i] == ' ' || s[i] == '\t')) i++;
            code_emit(out, th->code_plain, s + st, i - st);
            continue;
        }
        if (f.preproc && c == '#') {
            size_t st = i++;
            while (i < slen && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            code_emit(out, th->code_keyword, s + st, i - st);
            continue;
        }
        if (f.hash_comment && c == '#') {
            code_emit(out, th->code_comment, s + i, slen - i);
            break;
        }
        if (f.dash_comment && c == '-' && i + 1 < slen && s[i + 1] == '-') {
            code_emit(out, th->code_comment, s + i, slen - i);
            break;
        }
        if (f.slash_comment && c == '/' && i + 1 < slen && s[i + 1] == '/') {
            code_emit(out, th->code_comment, s + i, slen - i);
            break;
        }
        if (f.slash_comment && c == '/' && i + 1 < slen && s[i + 1] == '*') {
            const char* end = strstr(s + i + 2, "*/");
            size_t      n = end ? (size_t)(end + 2 - (s + i)) : slen - i;
            code_emit(out, th->code_comment, s + i, n);
            i += n;
            continue;
        }
        if (f.html_comment && c == '<' && i + 3 < slen && strncmp(s + i, "<!--", 4) == 0) {
            const char* end = strstr(s + i + 4, "-->");
            size_t      n = end ? (size_t)(end + 3 - (s + i)) : slen - i;
            code_emit(out, th->code_comment, s + i, n);
            i += n;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') {
            char   q = (char)c;
            size_t st = i++;
            bool   triple = i + 1 < slen && s[i] == q && s[i + 1] == q;
            if (triple) i += 2;
            while (i < slen) {
                if (s[i] == '\\' && i + 1 < slen) {
                    i += 2;
                    continue;
                }
                if (triple) {
                    if (i + 2 < slen && s[i] == q && s[i + 1] == q && s[i + 2] == q) {
                        i += 3;
                        break;
                    }
                } else if (s[i] == q) {
                    i++;
                    break;
                }
                i++;
            }
            bool key_col = false;
            if (f.json && q == '"') {
                size_t k = i;
                while (k < slen && (s[k] == ' ' || s[k] == '\t')) k++;
                key_col = k < slen && s[k] == ':';
            }
            code_emit(out, key_col ? th->code_key : th->code_string, s + st, i - st);
            continue;
        }
        if (isdigit(c)) {
            size_t st = i++;
            if (s[st] == '0' && i < slen && (s[i] == 'x' || s[i] == 'X')) {
                i++;
                while (i < slen && (isxdigit((unsigned char)s[i]) || s[i] == '_')) i++;
            } else if (s[st] == '0' && i < slen && (s[i] == 'b' || s[i] == 'B')) {
                i++;
                while (i < slen && (s[i] == '0' || s[i] == '1' || s[i] == '_')) i++;
            } else {
                while (i < slen && (isdigit((unsigned char)s[i]) || s[i] == '_' || s[i] == '.')) i++;
                if (i < slen && (s[i] == 'e' || s[i] == 'E')) {
                    i++;
                    if (i < slen && (s[i] == '+' || s[i] == '-')) i++;
                    while (i < slen && isdigit((unsigned char)s[i])) i++;
                }
                size_t k = i;
                while (k < slen && (s[k] == 'f' || s[k] == 'F' || s[k] == 'u' || s[k] == 'U' ||
                                    s[k] == 'l' || s[k] == 'L')) {
                    k++;
                }
                if (k > i && (k == slen || !code_is_id_char((unsigned char)s[k]))) i = k;
            }
            code_emit(out, th->code_number, s + st, i - st);
            continue;
        }
        if (code_is_id_start(c)) {
            size_t st = i++;
            while (i < slen && code_is_id_char((unsigned char)s[i])) i++;
            size_t      n = i - st;
            const char* color = th->code_plain;
            if (code_is_keyword(s + st, n)) {
                color = th->code_keyword;
            } else {
                size_t k = i;
                while (k < slen && (s[k] == ' ' || s[k] == '\t')) k++;
                if (k < slen && s[k] == '(') {
                    color = th->accent_bold;
                } else if (isupper((unsigned char)s[st])) {
                    color = th->accent;
                }
            }
            code_emit(out, color, s + st, n);
            continue;
        }
        code_emit(out, th->code_plain, s + i, 1);
        i++;
    }
    sb_free(&clean);
}
