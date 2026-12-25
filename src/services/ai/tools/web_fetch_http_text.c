#include "services/ai/tools/web_search_internal.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

size_t
mf_utf8_truncate(char* str, size_t max_bytes)
{
    if (!str) {
        return 0;
    }
    size_t len = strlen(str);
    if (len <= max_bytes) {
        return len;
    }
    size_t cut = max_bytes;
    /* Fall back to UTF-8 continuation byte 10xxxxxx (0x80..0xBF) */
    while (cut > 0 && ((unsigned char)str[cut] & 0xC0) == 0x80) {
        cut--;
    }
    /* Check whether the leading byte before cut got truncated, leaving insufficient continuation bytes */
    if (cut > 0) {
        unsigned char lead = (unsigned char)str[cut - 1];
        if ((lead & 0x80) != 0) {
            size_t need = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : (lead >= 0xC0) ? 2 : 1;
            if (max_bytes - (cut - 1) < need) {
                cut--;
            }
        }
    }
    str[cut] = '\0';
    return cut;
}

/* -------------------------------------------------------------------------- */
/* Text sanitization, HTML tag stripping and entity unescaping                                         */
/* -------------------------------------------------------------------------- */

char*
mf_web_html_unescape_entities(const char* src)
{
    if (!src) {
        return strdup("");
    }
    size_t len = strlen(src);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return strdup("");
    }

    size_t i = 0;
    size_t j = 0;
    while (i < len) {
        if (src[i] == '&') {
            if (strncmp(src + i, "&amp;", 5) == 0) {
                out[j++] = '&';
                i += 5;
            } else if (strncmp(src + i, "&quot;", 6) == 0) {
                out[j++] = '"';
                i += 6;
            } else if (strncmp(src + i, "&#39;", 5) == 0 || strncmp(src + i, "&apos;", 6) == 0) {
                out[j++] = '\'';
                i += (src[i + 1] == 'a' ? 6 : 5);
            } else if (strncmp(src + i, "&lt;", 4) == 0) {
                out[j++] = '<';
                i += 4;
            } else if (strncmp(src + i, "&gt;", 4) == 0) {
                out[j++] = '>';
                i += 4;
            } else if (strncmp(src + i, "&nbsp;", 6) == 0) {
                out[j++] = ' ';
                i += 6;
            } else if (strncmp(src + i, "&#183;", 6) == 0) {
                out[j++] = '-';
                i += 6;
            } else if (strncmp(src + i, "&ensp;", 6) == 0 || strncmp(src + i, "&emsp;", 6) == 0) {
                out[j++] = ' ';
                i += 6;
            } else {
                out[j++] = src[i++];
            }
        } else {
            out[j++] = src[i++];
        }
    }
    out[j] = '\0';
    return out;
}

char*
mf_web_html_strip_tags(const char* html)
{
    if (!html) {
        return strdup("");
    }
    size_t len = strlen(html);
    char*  out = (char*)malloc(len + 1);
    if (!out) {
        return strdup("");
    }

    size_t i = 0;
    size_t j = 0;
    bool   in_tag = false;

    while (i < len) {
        /* Skip <script>, <style>, <nav>, <header>, <footer> */
        if (!in_tag && strncasecmp(html + i, "<script", 7) == 0) {
            const char* end = strcasestr(html + i, "</script>");
            if (end) {
                i = (size_t)(end - html) + 9;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<style", 6) == 0) {
            const char* end = strcasestr(html + i, "</style>");
            if (end) {
                i = (size_t)(end - html) + 8;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<nav", 4) == 0) {
            const char* end = strcasestr(html + i, "</nav>");
            if (end) {
                i = (size_t)(end - html) + 6;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<header", 7) == 0) {
            const char* end = strcasestr(html + i, "</header>");
            if (end) {
                i = (size_t)(end - html) + 9;
                continue;
            }
        }
        if (!in_tag && strncasecmp(html + i, "<footer", 7) == 0) {
            const char* end = strcasestr(html + i, "</footer>");
            if (end) {
                i = (size_t)(end - html) + 9;
                continue;
            }
        }

        if (html[i] == '<') {
            in_tag = true;
            i++;
        } else if (html[i] == '>') {
            in_tag = false;
            i++;
            /* After a tag ends, insert a space if the previous char is neither space nor newline */
            if (j > 0 && out[j - 1] != ' ' && out[j - 1] != '\n') {
                out[j++] = ' ';
            }
        } else if (!in_tag) {
            char c = html[i++];
            if (c == '\r' || c == '\t') {
                c = ' ';
            }
            if (c == ' ' && j > 0 && out[j - 1] == ' ') {
                continue; /* Collapse excess spaces */
            }
            if (c == '\n' && j > 1 && out[j - 1] == '\n' && out[j - 2] == '\n') {
                continue; /* Collapse consecutive blank lines */
            }
            out[j++] = c;
        } else {
            i++;
        }
    }
    out[j] = '\0';

    char* unescaped = mf_web_html_unescape_entities(out);
    free(out);
    return unescaped;
}
