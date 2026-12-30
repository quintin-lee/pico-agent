#ifndef PICO_AGENT_CODING_REVIEW_INTERNAL_H
#define PICO_AGENT_CODING_REVIEW_INTERNAL_H

#include <stddef.h>

#define REVIEW_MAX_TARGETS      24
#define REVIEW_MAX_TARGET_FILE  256
#define REVIEW_MAX_TARGET_SYM   96
#define REVIEW_MAX_FILES        64

typedef struct {
    char        symbol[REVIEW_MAX_TARGET_SYM];
    char        file[REVIEW_MAX_TARGET_FILE];
    char        kind[32];
    const char* reason;
} coding_review_target_t;

typedef struct {
    coding_review_target_t items[REVIEW_MAX_TARGETS * 4];
    size_t                 count;
} coding_review_target_set_t;

void coding_review_changed_files_collect(const char* diff,
                                         char        files[REVIEW_MAX_FILES][REVIEW_MAX_TARGET_FILE],
                                         size_t*     count);
void coding_review_targets_collect(const char* diff, coding_review_target_set_t* set);
void coding_review_checks_collect(const char* diff, char out[][512], size_t* count);

#endif
