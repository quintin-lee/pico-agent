#ifndef PICO_AGENT_CODING_REVIEW_FINDINGS_H
#define PICO_AGENT_CODING_REVIEW_FINDINGS_H

#include "csilk/csilk.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char*  title;
    char*  body;
    char   priority[4];
    double confidence;
    char*  file_path;
    int    line_start;
    int    line_end;
    char*  suggestion;
    char*  suggested_code;
} coding_review_finding_t;

/** Release heap-owned fields of a finding (does not free the struct itself). */
void coding_review_finding_free(coding_review_finding_t* f);

/**
 * @brief Validate and record one structured review finding from tool args.
 * @param out        optional normalized copy (caller frees with
 *                   coding_review_finding_free).
 * @param err_buf    receives "report_finding: ..." on validation failure.
 * @return 0 on success, -1 on validation failure.
 */
int coding_review_findings_add_json(const csilk_json_t* args,
                                    coding_review_finding_t* out,
                                    char* err_buf,
                                    size_t err_cap);

int  coding_review_findings_count(void);
void coding_review_findings_clear(void);

/** JSON array of recorded findings (caller frees). */
char* coding_review_findings_snapshot_json(void);

/** Markdown section of recorded findings; empty string when none (caller frees). */
char* coding_review_findings_format_markdown(void);

#ifdef __cplusplus
}
#endif

#endif
