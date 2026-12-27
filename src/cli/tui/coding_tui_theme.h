#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef struct tui_theme_struct {
    const char* name;
    const char* desc;
    bool        is_light;
    bool        is_mono;

    /* Chrome & surfaces (must NOT contain ANSI_RESET) */
    const char* bg_header;
    const char* header_fg;
    const char* bg_selected;
    const char* bg_hint;
    const char* border;
    const char* border_dim;
    const char* divider;

    /* Foregrounds (must NOT contain ANSI_RESET) */
    const char* accent;
    const char* accent_bold;
    const char* secondary;
    const char* text;
    const char* text_bold;
    const char* muted;

    /* Status & roles (fg-only so they compose over bg_header & ANSI_BOLD) */
    const char* agent;
    const char* user;
    const char* success;
    const char* warning;
    const char* error;
    const char* error_bold;
    const char* info;

    /* Code syntax (must NOT contain ANSI_RESET) */
    const char* code_keyword;
    const char* code_string;
    const char* code_comment;
    const char* code_number;
    const char* code_key;
    const char* code_plain;
} tui_theme_t;

const tui_theme_t* tui_theme_list(size_t* out_count);
const char*        tui_theme_normalize(const char* name);
const tui_theme_t* tui_theme_get(const char* name);
size_t             tui_theme_format_names(char* out, size_t cap, const char* sep);
