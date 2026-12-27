#include "services/ai/coding/context/coding_output_sanitizer.h"
#include "services/ai/coding/context/coding_output_sanitizer_internal.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Failure-aware classification (JeikCode output_sanitizer port, C/C++/shell) */
/* -------------------------------------------------------------------------- */

static const char*
os_trimmed(const char* line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    return line;
}

static bool
os_starts_with(const char* s, const char* prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* Compilation/build progress roll lines (foldable noise). */
static bool
os_is_progress_line(const char* line)
{
    const char* t = os_trimmed(line);
    static const char* const k_prefixes[] = {
        "Compiling ", "Checking ", "Building ", "Downloaded ", "Scanning dependencies",
        "[INFO] Compiling ", "[INFO] Building ", "> Task :", "go: downloading ",
        "transforming...", "chunking...", "Restored ",
    };
    for (size_t i = 0; i < sizeof(k_prefixes) / sizeof(k_prefixes[0]); i++) {
        if (os_starts_with(t, k_prefixes[i])) {
            return true;
        }
    }
    /* C/C++ (Make/CMake/Ninja): "[ 45%] Building ..." / "[ 45%] Linking ..." */
    if (*t == '[' && (strstr(t, "%] Building") != NULL || strstr(t, "%] Linking") != NULL)) {
        return true;
    }
    return false;
}

/* Compiler/linter warning block start lines. */
static bool
os_is_warning_start(const char* line)
{
    const char* t = os_trimmed(line);
    static const char* const k_prefixes[] = {
        "warning:", "warning[", "Warning:", "[WARNING]", "w: ", "w: [", "w: /",
    };
    for (size_t i = 0; i < sizeof(k_prefixes) / sizeof(k_prefixes[0]); i++) {
        if (os_starts_with(t, k_prefixes[i])) {
            return true;
        }
    }
    return strstr(t, ": warning CS") != NULL || strstr(t, ": warning MSB") != NULL;
}

/* Continuation lines of a warning block (GCC/Clang caret/arrow/source lines). */
static bool
os_is_warning_continuation(const char* line)
{
    const char* t = os_trimmed(line);
    if (*t == '\0') {
        return true;
    }
    return *t == '>' || *t == '=' || *t == '|' || os_starts_with(t, "at ") ||
           (*t >= '0' && *t <= '9');
}

/* Passed-test roll lines (foldable noise before a failure). */
static bool
os_is_passed_test_line(const char* line)
{
    const char* t = os_trimmed(line);
    static const char* const k_prefixes[] = {
        "ok ", "PASS ", "PASSED", "✓", "[ PASSED ]", "--- PASS", "PASS:",
    };
    for (size_t i = 0; i < sizeof(k_prefixes) / sizeof(k_prefixes[0]); i++) {
        if (os_starts_with(t, k_prefixes[i])) {
            return true;
        }
    }
    return strstr(t, "... ok") != NULL || strstr(t, "... SUCCESS") != NULL;
}

/* Locate the first hard error marker in the text; returns a pointer into the
 * (NUL-terminated) buffer or NULL when no error marker is present. */
static const char*
os_find_first_error(const char* text)
{
    static const char* const k_error_markers[] = {
        "error:",  "error[",  "Error:",  "ERROR",   "FAILED",   "Failures:",
        "panic",   "Traceback", "Exception", "fatal:", "undefined reference",
        "compilation terminated", "AssertionError", "SyntaxError", "NameError",
        "TypeError", "ValueError", "BUILD FAILED", "npm ERR!",
    };
    const char* best = NULL;
    for (size_t i = 0; i < sizeof(k_error_markers) / sizeof(k_error_markers[0]); i++) {
        const char* p = strstr(text, k_error_markers[i]);
        if (p && (!best || p < best)) {
            best = p;
        }
    }
    /* Generic source-location error line: "file.ext:123:45:" (GCC/Clang/Rust/Go). */
    const char* p = text;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      len = nl ? (size_t)(nl - p) : strlen(p);
        for (size_t i = 1; i + 1 < len; i++) {
            if (p[i] == ':' && p[i - 1] != ' ' && p[i + 1] >= '0' && p[i + 1] <= '9') {
                size_t j = i + 1;
                while (j < len && p[j] >= '0' && p[j] <= '9') {
                    j++;
                }
                if (j < len && p[j] == ':') {
                    const char* cand = p;
                    if (!best || cand < best) {
                        best = cand;
                    }
                    break;
                }
            }
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return best;
}

/* -------------------------------------------------------------------------- */
/* Failure-aware public entrypoint                                             */
/* -------------------------------------------------------------------------- */

char*
coding_output_sanitize_failure(const char* text,
                               size_t      len,
                               size_t      budget,
                               bool        is_failure,
                               const char* artifact_id,
                               size_t*     out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!text || len == 0) {
        return strdup("");
    }
    if (budget == 0) {
        budget = 40u * 1024u;
    }

    /* Small outputs are never worth folding. */
    if (len < 512) {
        char* copy = (char*)malloc(len + 1);
        if (!copy) {
            return NULL;
        }
        memcpy(copy, text, len);
        copy[len] = '\0';
        if (out_len) {
            *out_len = len;
        }
        return copy;
    }

    size_t norm_len = 0;
    char*  norm = os_normalize(text, len, &norm_len);
    if (!norm) {
        return NULL;
    }

    char* result = NULL;
    if (is_failure) {
        const char* err = os_find_first_error(norm);
        if (err) {
            /* Temporarily NUL-terminate the whole text at the first error so
             * the pre-error region is a clean C string for line iteration;
             * restore afterwards. */
            char   saved = *err;
            *(char*)err = '\0';

            size_t pre_progress = 0;
            size_t pre_warning = 0;
            size_t pre_passed = 0;
            for (char* p = norm; *p; ) {
                char* nl = strchr(p, '\n');
                if (nl) {
                    *nl = '\0';
                }
                if (os_is_progress_line(p)) {
                    pre_progress++;
                } else if (os_is_warning_start(p)) {
                    pre_warning++;
                } else if (os_is_passed_test_line(p)) {
                    pre_passed++;
                }
                if (!nl) {
                    break;
                }
                *nl = '\n';
                p = nl + 1;
            }

            if (pre_warning >= 3 || pre_progress >= 4 || pre_passed >= 10) {
                os_buf_t out = {0};
                bool     ok = true;
                char     banner[640];
                if (artifact_id && artifact_id[0]) {
                    int bn = snprintf(banner, sizeof(banner),
                                      "\u26a0 [%zu build steps, %zu warnings, %zu passed tests omitted "
                                      "before first failure. Full log saved as artifact %s; use "
                                      "read_artifact id=\"%s\" (keyword or offset/limit) to inspect "
                                      "more.]\n\n",
                                      pre_progress, pre_warning, pre_passed, artifact_id, artifact_id);
                    if (bn < 0 || (size_t)bn >= sizeof(banner)) {
                        bn = (int)sizeof(banner) - 1;
                    }
                    ok = os_buf_append_n(&out, banner, (size_t)bn);
                } else {
                    int bn = snprintf(banner, sizeof(banner),
                                      "\u26a0 [%zu build steps, %zu warnings, %zu passed tests omitted "
                                      "before first failure.]\n\n",
                                      pre_progress, pre_warning, pre_passed);
                    if (bn < 0 || (size_t)bn >= sizeof(banner)) {
                        bn = (int)sizeof(banner) - 1;
                    }
                    ok = os_buf_append_n(&out, banner, (size_t)bn);
                }

                /* Condensed pre-error region: drop progress/passed/warning-block. */
                if (ok) {
                    bool in_warn = false;
                    for (char* p = norm; *p && ok; ) {
                        char* nl = strchr(p, '\n');
                        if (nl) {
                            *nl = '\0';
                        }
                        bool drop = false;
                        if (os_is_progress_line(p) || os_is_passed_test_line(p)) {
                            in_warn = false;
                            drop = true;
                        } else if (os_is_warning_start(p)) {
                            in_warn = true;
                            drop = true;
                        } else if (in_warn && os_is_warning_continuation(p)) {
                            drop = true;
                        } else {
                            in_warn = false;
                            drop = !os_buf_append_n(&out, p, strlen(p));
                            if (!drop) {
                                ok = os_buf_append_n(&out, "\n", 1);
                            }
                        }
                        (void)drop;
                        if (!nl) {
                            break;
                        }
                        *nl = '\n';
                        p = nl + 1;
                    }
                }

                /* Restore the temporarily NUL-terminated error boundary BEFORE
                 * measuring/appending the verbatim error tail. */
                *(char*)err = saved;

                /* Verbatim error tail (errors/panics/tracebacks/line numbers). */
                if (ok) {
                    ok = os_buf_append_n(&out, "\n", 1) &&
                         os_buf_append_n(&out, err, strlen(err));
                }

                if (ok && out.data) {
                    result = out.data;
                } else {
                    free(out.data);
                }
            } else {
                *(char*)err = saved; /* restore; nothing folded */
            }
        }
    }

    if (!result) {
        /* Nothing worth folding (success path or no dominant noise): delegate
         * to the generic budgeted sanitizer. */
        result = coding_output_sanitize(norm, norm_len, budget, out_len);
        free(norm);
        return result;
    }

    free(norm);
    if (out_len) {
        *out_len = strlen(result);
    }
    return result;
}
