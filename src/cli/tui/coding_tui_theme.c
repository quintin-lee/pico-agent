#include "cli/tui/coding_tui_theme.h"
#include "cli/tui/coding_tui_ansi.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static const tui_theme_t k_tui_themes[] = {
    {
        .name = "codex",
        .desc = "Default cyan/green Codex styling",
        .is_light = false,
        .is_mono = false,
        .bg_header = ANSI_BG_HEADER,
        .header_fg = ANSI_BOLD ANSI_WHITE,
        .bg_selected = ANSI_BG_SELECTED ANSI_BOLD ANSI_WHITE,
        .bg_hint = ANSI_BG_HINT ANSI_CYAN,
        .border = ANSI_CYAN,
        .border_dim = ANSI_DIM ANSI_CYAN,
        .divider = ANSI_DIM,
        .accent = ANSI_CYAN,
        .accent_bold = ANSI_BOLD ANSI_CYAN,
        .secondary = ANSI_MAGENTA,
        .text = ANSI_WHITE,
        .text_bold = ANSI_BOLD ANSI_WHITE,
        .muted = ANSI_DIM,
        .agent = ANSI_BOLD ANSI_GREEN,
        .user = ANSI_BOLD ANSI_CYAN,
        .success = ANSI_GREEN,
        .warning = ANSI_YELLOW,
        .error = ANSI_RED,
        .error_bold = ANSI_BOLD ANSI_RED,
        .info = ANSI_BLUE,
        .code_keyword = ANSI_BOLD ANSI_CYAN,
        .code_string = ANSI_YELLOW,
        .code_comment = ANSI_DIM ANSI_GREEN,
        .code_number = ANSI_MAGENTA,
        .code_key = ANSI_CYAN,
        .code_plain = ANSI_WHITE,
    },
    {
        .name = "nord",
        .desc = "Arctic cool-blue Nord palette",
        .is_light = false,
        .is_mono = false,
        .bg_header = "\x1b[48;5;237m",
        .header_fg = ANSI_BOLD "\x1b[38;5;254m",
        .bg_selected = "\x1b[48;5;60m" ANSI_BOLD "\x1b[38;5;254m",
        .bg_hint = "\x1b[48;5;236m\x1b[38;5;110m",
        .border = "\x1b[38;5;67m",
        .border_dim = ANSI_DIM "\x1b[38;5;67m",
        .divider = "\x1b[38;5;60m",
        .accent = "\x1b[38;5;110m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;110m",
        .secondary = "\x1b[38;5;139m",
        .text = "\x1b[38;5;254m",
        .text_bold = ANSI_BOLD "\x1b[38;5;254m",
        .muted = ANSI_DIM "\x1b[38;5;245m",
        .agent = ANSI_BOLD "\x1b[38;5;108m",
        .user = ANSI_BOLD "\x1b[38;5;110m",
        .success = "\x1b[38;5;108m",
        .warning = "\x1b[38;5;222m",
        .error = "\x1b[38;5;174m",
        .error_bold = ANSI_BOLD "\x1b[38;5;174m",
        .info = "\x1b[38;5;109m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;110m",
        .code_string = "\x1b[38;5;108m",
        .code_comment = ANSI_DIM "\x1b[38;5;245m",
        .code_number = "\x1b[38;5;139m",
        .code_key = "\x1b[38;5;109m",
        .code_plain = "\x1b[38;5;254m",
    },
    {
        .name = "dracula",
        .desc = "Vibrant purple & pink Dracula",
        .is_light = false,
        .is_mono = false,
        .bg_header = "\x1b[48;5;236m",
        .header_fg = ANSI_BOLD "\x1b[38;5;255m",
        .bg_selected = "\x1b[48;5;60m" ANSI_BOLD "\x1b[38;5;255m",
        .bg_hint = "\x1b[48;5;235m\x1b[38;5;141m",
        .border = "\x1b[38;5;141m",
        .border_dim = ANSI_DIM "\x1b[38;5;103m",
        .divider = "\x1b[38;5;103m",
        .accent = "\x1b[38;5;141m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;141m",
        .secondary = "\x1b[38;5;212m",
        .text = "\x1b[38;5;255m",
        .text_bold = ANSI_BOLD "\x1b[38;5;255m",
        .muted = "\x1b[38;5;103m",
        .agent = ANSI_BOLD "\x1b[38;5;84m",
        .user = ANSI_BOLD "\x1b[38;5;212m",
        .success = "\x1b[38;5;84m",
        .warning = "\x1b[38;5;228m",
        .error = "\x1b[38;5;210m",
        .error_bold = ANSI_BOLD "\x1b[38;5;210m",
        .info = "\x1b[38;5;117m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;212m",
        .code_string = "\x1b[38;5;228m",
        .code_comment = ANSI_DIM "\x1b[38;5;103m",
        .code_number = "\x1b[38;5;141m",
        .code_key = "\x1b[38;5;117m",
        .code_plain = "\x1b[38;5;255m",
    },
    {
        .name = "tokyonight",
        .desc = "Tokyo Night Storm blue & purple",
        .is_light = false,
        .is_mono = false,
        .bg_header = "\x1b[48;5;235m",
        .header_fg = ANSI_BOLD "\x1b[38;5;253m",
        .bg_selected = "\x1b[48;5;24m" ANSI_BOLD "\x1b[38;5;253m",
        .bg_hint = "\x1b[48;5;234m\x1b[38;5;111m",
        .border = "\x1b[38;5;111m",
        .border_dim = ANSI_DIM "\x1b[38;5;67m",
        .divider = "\x1b[38;5;238m",
        .accent = "\x1b[38;5;111m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;111m",
        .secondary = "\x1b[38;5;141m",
        .text = "\x1b[38;5;253m",
        .text_bold = ANSI_BOLD "\x1b[38;5;253m",
        .muted = "\x1b[38;5;244m",
        .agent = ANSI_BOLD "\x1b[38;5;115m",
        .user = ANSI_BOLD "\x1b[38;5;111m",
        .success = "\x1b[38;5;115m",
        .warning = "\x1b[38;5;215m",
        .error = "\x1b[38;5;204m",
        .error_bold = ANSI_BOLD "\x1b[38;5;204m",
        .info = "\x1b[38;5;80m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;141m",
        .code_string = "\x1b[38;5;115m",
        .code_comment = ANSI_DIM "\x1b[38;5;244m",
        .code_number = "\x1b[38;5;215m",
        .code_key = "\x1b[38;5;80m",
        .code_plain = "\x1b[38;5;253m",
    },
    {
        .name = "catppuccin",
        .desc = "Catppuccin Mocha pastel palette",
        .is_light = false,
        .is_mono = false,
        .bg_header = "\x1b[48;5;236m",
        .header_fg = ANSI_BOLD "\x1b[38;5;253m",
        .bg_selected = "\x1b[48;5;60m" ANSI_BOLD "\x1b[38;5;253m",
        .bg_hint = "\x1b[48;5;235m\x1b[38;5;183m",
        .border = "\x1b[38;5;183m",
        .border_dim = ANSI_DIM "\x1b[38;5;146m",
        .divider = "\x1b[38;5;240m",
        .accent = "\x1b[38;5;183m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;183m",
        .secondary = "\x1b[38;5;218m",
        .text = "\x1b[38;5;253m",
        .text_bold = ANSI_BOLD "\x1b[38;5;253m",
        .muted = "\x1b[38;5;245m",
        .agent = ANSI_BOLD "\x1b[38;5;150m",
        .user = ANSI_BOLD "\x1b[38;5;218m",
        .success = "\x1b[38;5;150m",
        .warning = "\x1b[38;5;223m",
        .error = "\x1b[38;5;211m",
        .error_bold = ANSI_BOLD "\x1b[38;5;211m",
        .info = "\x1b[38;5;117m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;183m",
        .code_string = "\x1b[38;5;150m",
        .code_comment = ANSI_DIM "\x1b[38;5;245m",
        .code_number = "\x1b[38;5;216m",
        .code_key = "\x1b[38;5;117m",
        .code_plain = "\x1b[38;5;253m",
    },
    {
        .name = "gruvbox",
        .desc = "Warm retro Gruvbox Dark",
        .is_light = false,
        .is_mono = false,
        .bg_header = "\x1b[48;5;237m",
        .header_fg = ANSI_BOLD "\x1b[38;5;223m",
        .bg_selected = "\x1b[48;5;94m" ANSI_BOLD "\x1b[38;5;223m",
        .bg_hint = "\x1b[48;5;235m\x1b[38;5;214m",
        .border = "\x1b[38;5;214m",
        .border_dim = ANSI_DIM "\x1b[38;5;172m",
        .divider = "\x1b[38;5;241m",
        .accent = "\x1b[38;5;214m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;214m",
        .secondary = "\x1b[38;5;175m",
        .text = "\x1b[38;5;223m",
        .text_bold = ANSI_BOLD "\x1b[38;5;223m",
        .muted = "\x1b[38;5;245m",
        .agent = ANSI_BOLD "\x1b[38;5;142m",
        .user = ANSI_BOLD "\x1b[38;5;214m",
        .success = "\x1b[38;5;142m",
        .warning = "\x1b[38;5;214m",
        .error = "\x1b[38;5;167m",
        .error_bold = ANSI_BOLD "\x1b[38;5;167m",
        .info = "\x1b[38;5;108m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;167m",
        .code_string = "\x1b[38;5;142m",
        .code_comment = ANSI_DIM "\x1b[38;5;245m",
        .code_number = "\x1b[38;5;175m",
        .code_key = "\x1b[38;5;108m",
        .code_plain = "\x1b[38;5;223m",
    },
    {
        .name = "onedark",
        .desc = "Atom One Dark balanced palette",
        .is_light = false,
        .is_mono = false,
        .bg_header = "\x1b[48;5;236m",
        .header_fg = ANSI_BOLD "\x1b[38;5;252m",
        .bg_selected = "\x1b[48;5;24m" ANSI_BOLD "\x1b[38;5;252m",
        .bg_hint = "\x1b[48;5;235m\x1b[38;5;75m",
        .border = "\x1b[38;5;75m",
        .border_dim = ANSI_DIM "\x1b[38;5;67m",
        .divider = "\x1b[38;5;239m",
        .accent = "\x1b[38;5;75m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;75m",
        .secondary = "\x1b[38;5;176m",
        .text = "\x1b[38;5;252m",
        .text_bold = ANSI_BOLD "\x1b[38;5;252m",
        .muted = "\x1b[38;5;244m",
        .agent = ANSI_BOLD "\x1b[38;5;114m",
        .user = ANSI_BOLD "\x1b[38;5;75m",
        .success = "\x1b[38;5;114m",
        .warning = "\x1b[38;5;180m",
        .error = "\x1b[38;5;204m",
        .error_bold = ANSI_BOLD "\x1b[38;5;204m",
        .info = "\x1b[38;5;73m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;176m",
        .code_string = "\x1b[38;5;114m",
        .code_comment = ANSI_DIM "\x1b[38;5;244m",
        .code_number = "\x1b[38;5;180m",
        .code_key = "\x1b[38;5;73m",
        .code_plain = "\x1b[38;5;252m",
    },
    {
        .name = "solarized",
        .desc = "Precision Solarized Dark palette",
        .is_light = false,
        .is_mono = false,
        .bg_header = "\x1b[48;5;235m",
        .header_fg = ANSI_BOLD "\x1b[38;5;250m",
        .bg_selected = "\x1b[48;5;23m" ANSI_BOLD "\x1b[38;5;254m",
        .bg_hint = "\x1b[48;5;234m\x1b[38;5;37m",
        .border = "\x1b[38;5;37m",
        .border_dim = ANSI_DIM "\x1b[38;5;242m",
        .divider = "\x1b[38;5;240m",
        .accent = "\x1b[38;5;37m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;37m",
        .secondary = "\x1b[38;5;61m",
        .text = "\x1b[38;5;250m",
        .text_bold = ANSI_BOLD "\x1b[38;5;250m",
        .muted = "\x1b[38;5;242m",
        .agent = ANSI_BOLD "\x1b[38;5;64m",
        .user = ANSI_BOLD "\x1b[38;5;33m",
        .success = "\x1b[38;5;64m",
        .warning = "\x1b[38;5;136m",
        .error = "\x1b[38;5;160m",
        .error_bold = ANSI_BOLD "\x1b[38;5;160m",
        .info = "\x1b[38;5;33m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;64m",
        .code_string = "\x1b[38;5;37m",
        .code_comment = ANSI_DIM "\x1b[38;5;242m",
        .code_number = "\x1b[38;5;166m",
        .code_key = "\x1b[38;5;33m",
        .code_plain = "\x1b[38;5;250m",
    },
    {
        .name = "light",
        .desc = "Daylight high-contrast (light terminals)",
        .is_light = true,
        .is_mono = false,
        .bg_header = "\x1b[48;5;254m",
        .header_fg = ANSI_BOLD "\x1b[38;5;235m",
        .bg_selected = "\x1b[48;5;153m" ANSI_BOLD "\x1b[38;5;232m",
        .bg_hint = "\x1b[48;5;255m\x1b[38;5;25m",
        .border = "\x1b[38;5;30m",
        .border_dim = "\x1b[38;5;246m",
        .divider = "\x1b[38;5;248m",
        .accent = "\x1b[38;5;25m",
        .accent_bold = ANSI_BOLD "\x1b[38;5;25m",
        .secondary = "\x1b[38;5;91m",
        .text = "\x1b[38;5;235m",
        .text_bold = ANSI_BOLD "\x1b[38;5;235m",
        .muted = "\x1b[38;5;243m",
        .agent = ANSI_BOLD "\x1b[38;5;28m",
        .user = ANSI_BOLD "\x1b[38;5;25m",
        .success = "\x1b[38;5;28m",
        .warning = "\x1b[38;5;130m",
        .error = "\x1b[38;5;160m",
        .error_bold = ANSI_BOLD "\x1b[38;5;160m",
        .info = "\x1b[38;5;30m",
        .code_keyword = ANSI_BOLD "\x1b[38;5;91m",
        .code_string = "\x1b[38;5;28m",
        .code_comment = "\x1b[38;5;243m",
        .code_number = "\x1b[38;5;130m",
        .code_key = "\x1b[38;5;25m",
        .code_plain = "\x1b[38;5;235m",
    },
    {
        .name = "mono",
        .desc = "Monochrome high-contrast (NO_COLOR friendly)",
        .is_light = false,
        .is_mono = true,
        .bg_header = "\x1b[7m",
        .header_fg = ANSI_BOLD,
        .bg_selected = "\x1b[7m" ANSI_BOLD,
        .bg_hint = ANSI_DIM,
        .border = "",
        .border_dim = ANSI_DIM,
        .divider = ANSI_DIM,
        .accent = ANSI_BOLD,
        .accent_bold = ANSI_BOLD,
        .secondary = ANSI_DIM,
        .text = "",
        .text_bold = ANSI_BOLD,
        .muted = ANSI_DIM,
        .agent = ANSI_BOLD,
        .user = ANSI_BOLD,
        .success = ANSI_BOLD,
        .warning = ANSI_BOLD,
        .error = ANSI_BOLD,
        .error_bold = ANSI_BOLD,
        .info = ANSI_DIM,
        .code_keyword = ANSI_BOLD,
        .code_string = "",
        .code_comment = ANSI_DIM,
        .code_number = ANSI_BOLD,
        .code_key = ANSI_BOLD,
        .code_plain = "",
    },
};

static const size_t k_tui_theme_count = sizeof(k_tui_themes) / sizeof(k_tui_themes[0]);

const tui_theme_t*
tui_theme_list(size_t* out_count)
{
    if (out_count) {
        *out_count = k_tui_theme_count;
    }
    return k_tui_themes;
}

const char*
tui_theme_normalize(const char* name)
{
    if (!name || !name[0]) {
        return NULL;
    }
    for (size_t i = 0; i < k_tui_theme_count; i++) {
        if (strcasecmp(name, k_tui_themes[i].name) == 0) {
            return k_tui_themes[i].name;
        }
    }
    if (strcasecmp(name, "default") == 0) {
        return "codex";
    }
    if (strcasecmp(name, "tokyo-night") == 0 || strcasecmp(name, "tokyo_night") == 0) {
        return "tokyonight";
    }
    if (strcasecmp(name, "catppuccin-mocha") == 0 || strcasecmp(name, "mocha") == 0) {
        return "catppuccin";
    }
    if (strcasecmp(name, "gruvbox-dark") == 0) {
        return "gruvbox";
    }
    if (strcasecmp(name, "one-dark") == 0 || strcasecmp(name, "one_dark") == 0) {
        return "onedark";
    }
    if (strcasecmp(name, "solarized-dark") == 0) {
        return "solarized";
    }
    if (strcasecmp(name, "daylight") == 0) {
        return "light";
    }
    if (strcasecmp(name, "monochrome") == 0 || strcasecmp(name, "no-color") == 0 ||
        strcasecmp(name, "nocolor") == 0) {
        return "mono";
    }
    return NULL;
}

const tui_theme_t*
tui_theme_get(const char* name)
{
    const char* norm = tui_theme_normalize(name);
    if (norm) {
        for (size_t i = 0; i < k_tui_theme_count; i++) {
            if (strcmp(k_tui_themes[i].name, norm) == 0) {
                return &k_tui_themes[i];
            }
        }
    }
    return &k_tui_themes[0];
}

size_t
tui_theme_format_names(char* out, size_t cap, const char* sep)
{
    if (!out || cap == 0) {
        return 0;
    }
    const char* s = sep ? sep : "|";
    size_t      pos = 0;
    out[0] = '\0';
    for (size_t i = 0; i < k_tui_theme_count; i++) {
        int w = snprintf(out + pos,
                         cap - pos,
                         "%s%s",
                         i > 0 ? s : "",
                         k_tui_themes[i].name);
        if (w < 0) {
            break;
        }
        if ((size_t)w >= cap - pos) {
            pos = cap - 1;
            out[pos] = '\0';
            break;
        }
        pos += (size_t)w;
    }
    return pos;
}
