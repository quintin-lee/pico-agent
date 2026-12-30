#include "services/ai/coding/review/coding_review_internal.h"
#include "services/ai/coding/review/coding_review_impact_plan.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool
ends_with_ci(const char* s, const char* suffix)
{
    size_t sl = strlen(s), xl = strlen(suffix);
    return sl >= xl && strcasecmp(s + sl - xl, suffix) == 0;
}

static bool
starts_with(const char* s, const char* prefix)
{
    return s && prefix && strncmp(s, prefix, strlen(prefix)) == 0;
}

bool
coding_review_diff_is_low_signal_file(const char* path)
{
    if (!path || !path[0]) {
        return false;
    }
    char lower[512];
    size_t n = strlen(path);
    if (n >= sizeof(lower)) {
        n = sizeof(lower) - 1;
    }
    for (size_t i = 0; i < n; i++) {
        lower[i] = (char)tolower((unsigned char)path[i]);
    }
    lower[n] = '\0';
    const char* base = strrchr(lower, '/');
    base = base ? base + 1 : lower;
    static const char* const suffixes[] = {
        ".lock", "cargo.lock", "go.sum", "package-lock.json", "pnpm-lock.yaml",
        "yarn.lock", ".md", ".markdown", ".txt", ".rst", ".adoc",
    };
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        if (ends_with_ci(lower, suffixes[i])) {
            return true;
        }
    }
    static const char* const bases[] = {
        "commands.json", "manifest.yml", "manifest.yaml", ".audit-result.json",
        ".feedback-state.json", ".submit-state.json", ".packaged",
    };
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        if (strcmp(base, bases[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
looks_like_symbol(const char* w, size_t n)
{
    if (!w || n < 3 || n >= REVIEW_MAX_TARGET_SYM) {
        return false;
    }
    static const char* const kw[] = {
        "pub", "fn", "let", "mut", "self", "Self", "Some", "None", "true", "false",
        "String", "Option", "Result", "Vec", "use", "mod", "impl", "static", "void",
        "const", "return", "int", "char", "if", "else", "for", "while", "struct",
        "enum", "typedef", "class", "function", "def", "interface", "public",
        "private", "switch", "case", "break", "continue", "sizeof", "unsigned",
        "signed", "long", "short", "float", "double", "bool", "auto", "new",
    };
    char tmp[REVIEW_MAX_TARGET_SYM];
    memcpy(tmp, w, n);
    tmp[n] = '\0';
    for (size_t i = 0; i < sizeof(kw) / sizeof(kw[0]); i++) {
        if (strcmp(tmp, kw[i]) == 0) {
            return false;
        }
    }
    bool alpha = false, underscore = false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (isalpha(c)) {
            alpha = true;
        }
        if (tmp[i] == '_') {
            underscore = true;
        }
    }
    if (!alpha) {
        return false;
    }
    if (underscore) {
        return true;
    }
    return isupper((unsigned char)tmp[0]) != 0;
}

static bool
contains_ci(const char* hay, const char* needle)
{
    if (!hay || !needle) {
        return false;
    }
    size_t nl = strlen(needle);
    if (nl == 0) {
        return true;
    }
    for (const char* p = hay; *p; p++) {
        if (strncasecmp(p, needle, nl) == 0) {
            return true;
        }
    }
    return false;
}

static bool
has_lifecycle_keyword(const char* text)
{
    return contains_ci(text, "event") || contains_ci(text, "phase") ||
           contains_ci(text, "state") || contains_ci(text, "finish") ||
           contains_ci(text, "turn") || contains_ci(text, "goal");
}

static bool
classify_lifecycle(const char* symbol, const char* code)
{
    return has_lifecycle_keyword(symbol) || has_lifecycle_keyword(code);
}

void
coding_review_changed_files_collect(const char* diff,
                                    char        files[REVIEW_MAX_FILES][REVIEW_MAX_TARGET_FILE],
                                    size_t*     count)
{
    *count = 0;
    const char* p = diff ? diff : "";
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
        if (llen > 4 && strncmp(p, "+++ ", 4) == 0) {
            char path[REVIEW_MAX_TARGET_FILE];
            size_t n = llen - 4;
            if (n >= sizeof(path)) {
                n = sizeof(path) - 1;
            }
            memcpy(path, p + 4, n);
            path[n] = '\0';
            char* s = path;
            while (*s && isspace((unsigned char)*s)) {
                s++;
            }
            char* e = s + strlen(s);
            while (e > s && isspace((unsigned char)e[-1])) {
                e--;
            }
            *e = '\0';
            if (strcmp(s, "/dev/null") != 0) {
                if (strncmp(s, "b/", 2) == 0) {
                    s += 2;
                }
                if (*s && *count < REVIEW_MAX_FILES) {
                    bool dup = false;
                    for (size_t i = 0; i < *count; i++) {
                        if (strcmp(files[i], s) == 0) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup) {
                        snprintf(files[(*count)++], REVIEW_MAX_TARGET_FILE, "%s", s);
                    }
                }
            }
        }
        if (nl) {
            p = nl + 1;
        } else {
            p += llen;
        }
    }
}

static void
target_add(coding_review_target_set_t* set, const char* symbol, const char* file,
           const char* kind, const char* reason)
{
    if (!set || !symbol || !symbol[0] || !file || !file[0] || set->count >= 96) {
        return;
    }
    for (size_t i = 0; i < set->count; i++) {
        if (strcmp(set->items[i].symbol, symbol) == 0 &&
            strcmp(set->items[i].file, file) == 0 &&
            strcmp(set->items[i].kind, kind) == 0) {
            return;
        }
    }
    coding_review_target_t* t = &set->items[set->count++];
    snprintf(t->symbol, sizeof(t->symbol), "%s", symbol);
    snprintf(t->file, sizeof(t->file), "%s", file);
    snprintf(t->kind, sizeof(t->kind), "%s", kind);
    t->reason = reason;
}

static void
extract_symbols_from_words(const char* text, char out[][REVIEW_MAX_TARGET_SYM], size_t* count,
                           size_t max)
{
    *count = 0;
    if (!text) {
        return;
    }
    const char* p = text;
    while (*p && *count < max) {
        while (*p && !(isalnum((unsigned char)*p) || *p == '_')) {
            p++;
        }
        const char* start = p;
        while (*p && (isalnum((unsigned char)*p) || *p == '_')) {
            p++;
        }
        size_t n = (size_t)(p - start);
        if (looks_like_symbol(start, n)) {
            char tmp[REVIEW_MAX_TARGET_SYM];
            memcpy(tmp, start, n);
            tmp[n] = '\0';
            bool dup = false;
            for (size_t i = 0; i < *count; i++) {
                if (strcmp(out[i], tmp) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                snprintf(out[(*count)++], REVIEW_MAX_TARGET_SYM, "%s", tmp);
            }
        }
    }
}

static bool
word_looks_lifecycle(const char* w)
{
    size_t n = strlen(w);
    if (n >= 5 && (ends_with_ci(w, "Event") || ends_with_ci(w, "Update") ||
                   ends_with_ci(w, "Phase") || ends_with_ci(w, "State"))) {
        return true;
    }
    return contains_ci(w, "finish") || contains_ci(w, "turncomplete") ||
           contains_ci(w, "cancel") || contains_ci(w, "goal") || contains_ci(w, "status");
}

static void
related_lifecycle(coding_review_target_set_t* set, const char* sym, const char* file)
{
    const char* reason = "paired lifecycle events and terminal notifications must be checked together for ordering regressions";
    if (contains_ci(sym, "finish_turn") || contains_ci(sym, "finish")) {
        target_add(set, "TurnComplete", file, "state/lifecycle", reason);
        target_add(set, "GoalUpdate", file, "state/lifecycle", reason);
        target_add(set, "PhaseChange", file, "state/lifecycle", reason);
        target_add(set, "Idle", file, "state/lifecycle", reason);
    } else if (contains_ci(sym, "goalupdate") || contains_ci(sym, "goal_update")) {
        target_add(set, "TurnComplete", file, "state/lifecycle", reason);
        target_add(set, "finish_turn", file, "state/lifecycle", reason);
        target_add(set, "PhaseChange", file, "state/lifecycle", reason);
    } else if (contains_ci(sym, "turncomplete") || contains_ci(sym, "turn_complete")) {
        target_add(set, "GoalUpdate", file, "state/lifecycle", reason);
        target_add(set, "finish_turn", file, "state/lifecycle", reason);
        target_add(set, "PhaseChange", file, "state/lifecycle", reason);
    }
}

static bool
starts_metadata(const char* line)
{
    static const char* const prefixes[] = {
        "diff --git", "index ", "--- ", "+++ ", "new file mode", "deleted file mode",
        "old mode", "new mode", "similarity index", "rename from", "rename to",
        "Binary files",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (starts_with(line, prefixes[i])) {
            return true;
        }
    }
    return false;
}

void
coding_review_targets_collect(const char* diff, coding_review_target_set_t* set)
{
    memset(set, 0, sizeof(*set));
    char        current_file[REVIEW_MAX_TARGET_FILE] = {0};
    const char* p = diff ? diff : "";
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
        char        line[2048];
        size_t      n = llen < sizeof(line) - 1 ? llen : sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = '\0';

        if (starts_with(line, "+++ ")) {
            const char* rest = line + 4;
            while (*rest && isspace((unsigned char)*rest)) {
                rest++;
            }
            if (strcmp(rest, "/dev/null") == 0) {
                current_file[0] = '\0';
            } else {
                if (strncmp(rest, "b/", 2) == 0) {
                    rest += 2;
                }
                snprintf(current_file, sizeof(current_file), "%.*s",
                         (int)(sizeof(current_file) - 1), rest);
            }
        } else if (current_file[0] && !coding_review_diff_is_low_signal_file(current_file) &&
                   !starts_metadata(line)) {
            if (starts_with(line, "@@")) {
                const char* last = strstr(line + 2, "@@");
                const char* hdr = last ? last + 2 : line + 2;
                char        syms[3][REVIEW_MAX_TARGET_SYM];
                size_t      sc = 0;
                extract_symbols_from_words(hdr, syms, &sc, 3);
                for (size_t i = 0; i < sc; i++) {
                    target_add(set, syms[i], current_file, "changed symbol",
                               "the hunk changes a named code region; check callers, callees, and contract consumers");
                }
            } else {
                bool        added = line[0] == '+';
                const char* code = line;
                if (line[0] == '+' || line[0] == ' ') {
                    code = line + 1;
                }
                while (*code && isspace((unsigned char)*code)) {
                    code++;
                }
                if (*code) {
                    char   words[16][REVIEW_MAX_TARGET_SYM];
                    size_t wc = 0;
                    extract_symbols_from_words(code, words, &wc, 16);
                    for (size_t i = 0; i < wc && i < 8; i++) {
                        if (word_looks_lifecycle(words[i])) {
                            target_add(set, words[i], current_file, "state/lifecycle",
                                       "event, phase, status, or turn lifecycle changes require checking producers and consumers in order");
                            related_lifecycle(set, words[i], current_file);
                        }
                    }
                    if (added) {
                        for (size_t i = 0; i < wc && i < 2; i++) {
                            const char* sym = words[i];
                            if (looks_like_symbol(sym, strlen(sym))) {
                                bool life = classify_lifecycle(sym, code);
                                target_add(set, sym, current_file,
                                           life ? "state/lifecycle" : "changed symbol",
                                           life ? "state-machine or event lifecycle changes can break producer/consumer ordering and cancellation paths"
                                                : "the hunk changes a named code region; check callers, callees, and contract consumers");
                                if (life) {
                                    related_lifecycle(set, sym, current_file);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (nl) {
            p = nl + 1;
        } else {
            p += llen;
        }
    }
}
