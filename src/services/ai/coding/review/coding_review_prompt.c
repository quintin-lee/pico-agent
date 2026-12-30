#include "services/ai/coding/review/coding_review_internal.h"
#include "services/ai/coding/review/coding_review_impact_plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char*  data;
    size_t len;
    size_t cap;
    bool   oom;
} pbuf_t;

static void
pb_reserve(pbuf_t* b, size_t extra)
{
    if (b->oom) {
        return;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) {
        return;
    }
    size_t ncap = b->cap ? b->cap * 2 : 2048;
    while (ncap < need) {
        ncap *= 2;
    }
    char* p = (char*)realloc(b->data, ncap);
    if (!p) {
        b->oom = true;
        return;
    }
    b->data = p;
    b->cap = ncap;
}

static void
pb_s(pbuf_t* b, const char* s)
{
    if (!s || b->oom) {
        return;
    }
    size_t n = strlen(s);
    pb_reserve(b, n);
    if (b->oom) {
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void
pb_line(pbuf_t* b, const char* prefix, const char* value, const char* suffix)
{
    pb_s(b, prefix);
    pb_s(b, value ? value : "");
    pb_s(b, suffix);
}

static void
render_target(pbuf_t* b, const coding_review_target_t* t)
{
    pb_line(b, "\n- `", t->symbol, "` in `");
    pb_line(b, "", t->file, "`");
    pb_line(b, " [", t->kind, "]\n");
    pb_line(b, "  - why: ", t->reason ? t->reason : "", "\n");
    pb_line(b, "  - code-graph recipe: `read_file` the hunk; `lsp_query` query=`", t->symbol,
            "` on the module directory for callers/callees.\n");
}

char*
coding_review_render_impact_plan(const char* diff)
{
    if (!diff) {
        diff = "";
    }
    pbuf_t b = {0};
    pb_s(&b, "## Review impact plan (deterministic, code-graph guided)\n\n"
             "Use this plan to keep exploration bounded. Prefer code-intelligence tools over "
             "broad grep/read loops. The DIFF remains authoritative.\n\n");

    char   files[REVIEW_MAX_FILES][REVIEW_MAX_TARGET_FILE];
    size_t fcount = 0;
    coding_review_changed_files_collect(diff, files, &fcount);
    if (fcount == 0) {
        pb_s(&b, "- Changed files: none parsed from the diff.\n");
    } else {
        pb_s(&b, "- Changed files:\n");
        for (size_t i = 0; i < fcount; i++) {
            pb_line(&b, "  - ", files[i], "\n");
        }
    }

    coding_review_target_set_t targets;
    coding_review_targets_collect(diff, &targets);
    char   checks[8][512];
    size_t ccount = 0;
    coding_review_checks_collect(diff, checks, &ccount);
    if (ccount > 0) {
        pb_s(&b, "\nLifecycle contract checks:\n");
        for (size_t i = 0; i < ccount; i++) {
            pb_line(&b, "- ", checks[i], "\n");
        }
    }

    if (targets.count == 0) {
        pb_s(&b, "\nNo high-risk symbol targets were inferred. Review the changed hunks and only "
                 "use deeper code-graph tools if a hunk changes runtime behavior, dependency "
                 "resolution, or public contracts.\n");
    } else {
        for (size_t i = 0; i < targets.count; i++) {
            for (size_t j = i + 1; j < targets.count; j++) {
                int cmp = strcmp(targets.items[i].file, targets.items[j].file);
                if (cmp == 0) {
                    cmp = strcmp(targets.items[i].symbol, targets.items[j].symbol);
                }
                if (cmp == 0) {
                    cmp = strcmp(targets.items[i].kind, targets.items[j].kind);
                }
                if (cmp > 0) {
                    coding_review_target_t tmp = targets.items[i];
                    targets.items[i] = targets.items[j];
                    targets.items[j] = tmp;
                }
            }
        }
        size_t limit = targets.count < REVIEW_MAX_TARGETS ? targets.count : REVIEW_MAX_TARGETS;
        pb_s(&b, "\nHigh-risk review targets. For each target, first inspect the changed hunk, "
                 "then use `lsp_query` and `file_outline` on the containing module for call-graph "
                 "and local context. Do not conclude clean until these target contracts are "
                 "checked:\n");
        for (size_t i = 0; i < limit; i++) {
            render_target(&b, &targets.items[i]);
        }
    }
    if (b.oom) {
        free(b.data);
        return NULL;
    }
    return b.data ? b.data : strdup("");
}

char*
coding_review_build_prompt(const char* diff,
                           const char* title,
                           const char* notes,
                           size_t      max_diff_bytes)
{
    if (!diff) {
        diff = "";
    }
    if (max_diff_bytes == 0) {
        max_diff_bytes = 48000;
    }
    size_t dlen = strlen(diff);
    size_t keep = dlen <= max_diff_bytes ? dlen : max_diff_bytes;
    if (keep < dlen) {
        while (keep > 0 && ((unsigned char)diff[keep] & 0xC0) == 0x80) {
            keep--;
        }
    }
    char* slice = (char*)malloc(keep + 1);
    if (!slice) {
        return NULL;
    }
    memcpy(slice, diff, keep);
    slice[keep] = '\0';
    bool truncated = keep < dlen;

    char* annotated = coding_review_annotate_diff(slice);
    free(slice);
    if (!annotated) {
        return NULL;
    }
    char* plan = coding_review_render_impact_plan(diff);
    if (!plan) {
        free(annotated);
        return NULL;
    }
    char   files[REVIEW_MAX_FILES][REVIEW_MAX_TARGET_FILE];
    size_t fcount = 0;
    coding_review_changed_files_collect(diff, files, &fcount);

    pbuf_t b = {0};
    pb_s(&b, "Code review the diff below for bugs, security issues, edge cases, regressions, "
             "and missing tests.");
    if (title && title[0]) {
        pb_line(&b, "\nTitle: ", title, "\n");
    }
    pb_s(&b, "\nCite `file:line`. Do NOT modify files.\n");
    pb_s(&b, "Each hunk line is prefixed with its real file line number (`N: `) — use these "
             "numbers for `line_start`/`line_end`. Use `report_finding` for each distinct real "
             "issue (priority P0-P3, confidence 0..1, file_path, line_start, line_end, "
             "suggestion, and optional suggested_code).\n");
    if (notes && notes[0]) {
        pb_line(&b, "\nAdditional instructions:\n", notes, "\n");
    }
    if (fcount > 0) {
        char hdr[256];
        snprintf(hdr, sizeof(hdr),
                 "\nYou MUST review EVERY one of the %zu changed file(s) listed below, one at a "
                 "time. In your closing summary, list each changed file and confirm you reviewed "
                 "it (write \"no issues\" for the clean ones).\n\nChanged files to review:\n",
                 fcount);
        pb_s(&b, hdr);
        for (size_t i = 0; i < fcount; i++) {
            pb_line(&b, "- ", files[i], "\n");
        }
    }
    pb_s(&b, "\n");
    pb_s(&b, plan);
    pb_s(&b, "\n```diff\n");
    pb_s(&b, annotated);
    if (annotated[0] && annotated[strlen(annotated) - 1] != '\n') {
        pb_s(&b, "\n");
    }
    pb_s(&b, "```\n");
    if (truncated) {
        char note[160];
        snprintf(note, sizeof(note),
                 "[diff truncated at %zuKB; inspect remaining files via read_file/shell_exec]\n",
                 max_diff_bytes / 1024);
        pb_s(&b, note);
    }
    free(plan);
    free(annotated);
    if (b.oom) {
        free(b.data);
        return NULL;
    }
    return b.data ? b.data : strdup("");
}
