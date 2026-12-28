/* coding_tui_banner_art.h — glyph tables for the TUI welcome banner. */
#ifndef CODING_TUI_BANNER_ART_H
#define CODING_TUI_BANNER_ART_H

/* 4-row sleek rounded-block "PICO-AGENT" wordmark (25 + 5 + 38 = 68 cols). */
static const char* const k_block_pico[4] = {
    "██████▄ ██ ▄█████ ▄█████▄",
    "██   ██ ██ ██     ██   ██",
    "██████▀ ██ ██     ██   ██",
    "██      ██ ▀█████ ▀█████▀",
};

static const char* const k_block_dash[4] = {
    "     ",
    "     ",
    " ▄▄▄ ",
    "     ",
};

static const char* const k_block_agent[4] = {
    "▄█████▄ ▄█████ ██████ ███  ██ ████████",
    "██   ██ ██     ██     ████ ██    ██   ",
    "███████ ██ ███ █████  ██ ████    ██   ",
    "██   ██ ▀█████ ██████ ██  ███    ██   ",
};

/* 3-row half-block "pico-agent" wordmark for medium widths (16 + 5 + 24 = 45 cols). */
static const char* const k_half_pico[3] = {
    "█▀▀█ ▀ █▀▀ █▀▀█ ",
    "█▄▄█ █ █   █  █ ",
    "█    ▀ ▀▀▀ ▀▀▀▀ ",
};

static const char* const k_half_dash[3] = {
    "     ",
    "▀▀▀  ",
    "     ",
};

static const char* const k_half_agent[3] = {
    "█▀▀█ █▀▀▀ █▀▀ █▀▀▄ ▀▀█▀▀",
    "█▄▄█ █ ▀█ █▀▀ █  █   █  ",
    "▀  ▀ ▀▀▀▀ ▀▀▀ ▀  ▀   ▀  ",
};

#endif /* CODING_TUI_BANNER_ART_H */
