#include "services/ai/coding/review/coding_review_internal.h"
#include "services/ai/coding/review/coding_review_impact_plan.h"

#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>

static bool
starts_with(const char* s, const char* prefix)
{
    return s && prefix && strncmp(s, prefix, strlen(prefix)) == 0;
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
terminal_event_line(const char* code)
{
    if (!code) {
        return false;
    }
    if (contains_ci(code, "finish_turn") || contains_ci(code, "turncomplete") ||
        contains_ci(code, "turn_complete")) {
        return true;
    }
    if (contains_ci(code, "phasechange") || contains_ci(code, "phase_change")) {
        return contains_ci(code, "idle") || contains_ci(code, "cancel");
    }
    return false;
}

static bool
mentions_follow_up(const char* code)
{
    return code && (contains_ci(code, "goal_update") || contains_ci(code, "goalupdate") ||
                    contains_ci(code, "phasechange") || contains_ci(code, "phase_change") ||
                    contains_ci(code, "tokenusage") || strstr(code, "emit(") != NULL);
}

static void
flush_hunk(const char* file, bool added_terminal, bool removed_terminal, bool follow_up,
           char out[][512], size_t* count)
{
    if (!file || !file[0] || coding_review_diff_is_low_signal_file(file) || !added_terminal ||
        !follow_up) {
        return;
    }
    char msg[512];
    if (removed_terminal) {
        snprintf(msg, sizeof(msg),
                 "`%s` reorders a terminal event around a follow-up update. Verify consumers "
                 "still receive and process the follow-up update after the terminal event, "
                 "especially non-goal turns and UIs that stop reading on `TurnComplete`/idle phase.",
                 file);
    } else {
        snprintf(msg, sizeof(msg),
                 "`%s` emits a terminal event in the same hunk as follow-up update/event "
                 "emission. Verify terminal handling does not close the turn before later "
                 "updates are delivered, especially non-goal paths.",
                 file);
    }
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(out[i], msg) == 0) {
            return;
        }
    }
    if (*count < 8) {
        snprintf(out[(*count)++], 512, "%s", msg);
    }
}

void
coding_review_checks_collect(const char* diff, char out[][512], size_t* count)
{
    *count = 0;
    char        current_file[REVIEW_MAX_TARGET_FILE] = {0};
    bool        has_added_terminal = false;
    bool        has_removed_terminal = false;
    bool        has_follow_up = false;
    const char* p = diff ? diff : "";
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t      llen = nl ? (size_t)(nl - p) : strlen(p);
        char        line[2048];
        size_t      n = llen < sizeof(line) - 1 ? llen : sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = '\0';

        if (starts_with(line, "+++ ") || starts_with(line, "@@")) {
            flush_hunk(current_file, has_added_terminal, has_removed_terminal, has_follow_up,
                       out, count);
            has_added_terminal = false;
            has_removed_terminal = false;
            has_follow_up = false;
        }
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
                   !starts_with(line, "diff --git") && !starts_with(line, "index ")) {
            if (line[0] == '+' && !starts_with(line, "+++")) {
                if (terminal_event_line(line + 1)) {
                    has_added_terminal = true;
                }
                if (mentions_follow_up(line + 1)) {
                    has_follow_up = true;
                }
            } else if (line[0] == '-' && !starts_with(line, "---")) {
                if (terminal_event_line(line + 1)) {
                    has_removed_terminal = true;
                }
                if (mentions_follow_up(line + 1)) {
                    has_follow_up = true;
                }
            } else if (line[0] == ' ' && line[1] && mentions_follow_up(line + 1)) {
                has_follow_up = true;
            }
        }
        if (nl) {
            p = nl + 1;
        } else {
            p += llen;
        }
    }
    flush_hunk(current_file, has_added_terminal, has_removed_terminal, has_follow_up, out, count);
}
