#include "cli/config/coding_config.h"
#include "cli/config/coding_config_toml_priv.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

csilk_json_t*
pico_coding_toml_parse_file_ex(const char* path,
                               bool        strict,
                               bool*       out_found,
                               char*       err_buf,
                               size_t      err_cap)
{
    if (out_found) {
        *out_found = false;
    }
    if (err_buf && err_cap > 0) {
        err_buf[0] = '\0';
    }
    if (!path || !path[0]) {
        return NULL;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        if (errno != ENOENT && strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "failed to open TOML config %s: %s", path, strerror(errno));
        }
        return NULL;
    }
    if (out_found) {
        *out_found = true;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > 512 * 1024) {
        fclose(fp);
        if (strict && err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "invalid TOML config file: %s", path);
        }
        return NULL;
    }
    char* buf = (char*)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = (st.st_size > 0) ? fread(buf, 1, (size_t)st.st_size, fp) : 0;
    fclose(fp);
    buf[n] = '\0';

    csilk_json_t* root = csilk_json_object();
    csilk_json_t* cur_tbl = root;
    const char*   p = buf;
    int           line_no = 1;

    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == '#') {
            if (*p == '#') {
                while (*p && *p != '\n') {
                    p++;
                }
            } else if (*p == '\n') {
                line_no++;
                p++;
            } else {
                p++;
            }
        }
        if (!*p) {
            break;
        }
        if (*p == '[') {
            p++;
            bool is_arr_tbl = (*p == '[');
            if (is_arr_tbl) {
                p++;
            }
            char   t_segs[6][PATH_MAX];
            size_t t_cnt = 0;
            while (*p && *p != ']' && *p != '\n' && t_cnt < 6) {
                if (!coding_config_toml_priv_parse_key_segment(&p, t_segs[t_cnt], sizeof(t_segs[0]))) {
                    break;
                }
                t_cnt++;
                coding_config_toml_priv_skip_ws(&p);
                if (*p == '.') {
                    p++;
                    continue;
                }
                break;
            }
            coding_config_toml_priv_skip_ws(&p);
            bool closed_ok = is_arr_tbl ? (p[0] == ']' && p[1] == ']') : (p[0] == ']');
            if (strict && (t_cnt == 0 || !closed_ok)) {
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "invalid TOML table header in %s:%d", path, line_no);
                }
                csilk_json_free(root);
                free(buf);
                return NULL;
            }
            while (*p && *p != '\n') {
                p++;
            }
            if (t_cnt == 0) {
                cur_tbl = root;
                continue;
            }
            csilk_json_t* tbl = root;
            for (size_t si = 0; si + 1 < t_cnt && tbl; si++) {
                csilk_json_t* existing = csilk_json_get(tbl, t_segs[si]);
                if (existing && csilk_json_is_array(existing) &&
                    csilk_json_array_size(existing) > 0) {
                    tbl = csilk_json_array_get(existing, csilk_json_array_size(existing) - 1);
                } else {
                    tbl = coding_config_toml_priv_ensure_child_object(tbl, t_segs[si]);
                }
            }
            if (!tbl) {
                cur_tbl = root;
            } else if (is_arr_tbl) {
                const char*   leaf = t_segs[t_cnt - 1];
                csilk_json_t* arr = csilk_json_get(tbl, leaf);
                if (!arr || !csilk_json_is_array(arr)) {
                    csilk_json_t* new_arr = csilk_json_array();
                    coding_config_toml_priv_set_object_value(tbl, leaf, new_arr);
                    arr = csilk_json_get(tbl, leaf);
                }
                csilk_json_t* item = csilk_json_object();
                if (arr && item) {
                    csilk_json_array_append(arr, item);
                    cur_tbl = csilk_json_array_get(arr, csilk_json_array_size(arr) - 1);
                } else {
                    csilk_json_free(item);
                    cur_tbl = root;
                }
            } else {
                cur_tbl = coding_config_toml_priv_ensure_child_object(tbl, t_segs[t_cnt - 1]);
                if (!cur_tbl) {
                    cur_tbl = root;
                }
            }
            continue;
        }

        /* Dotted key path = value */
        char   segs[6][PATH_MAX];
        size_t scnt = 0;
        while (*p && scnt < 6) {
            if (!coding_config_toml_priv_parse_key_segment(&p, segs[scnt], sizeof(segs[0]))) {
                break;
            }
            scnt++;
            coding_config_toml_priv_skip_ws(&p);
            if (*p == '.') {
                p++;
                continue;
            }
            break;
        }
        coding_config_toml_priv_skip_ws(&p);
        if (scnt == 0 || *p != '=') {
            if (strict) {
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "invalid TOML assignment in %s:%d", path, line_no);
                }
                csilk_json_free(root);
                free(buf);
                return NULL;
            }
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        p++;
        csilk_json_t* val = coding_config_toml_priv_parse_value(&p, 0);
        if (strict && !val) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "invalid TOML value in %s:%d", path, line_no);
            }
            csilk_json_free(root);
            free(buf);
            return NULL;
        }
        if (val) {
            csilk_json_t* dst = cur_tbl;
            for (size_t i = 0; i + 1 < scnt && dst; i++) {
                dst = coding_config_toml_priv_ensure_child_object(dst, segs[i]);
            }
            if (dst) {
                coding_config_toml_priv_set_object_value(dst, segs[scnt - 1], val);
            } else {
                csilk_json_free(val);
            }
        }
        while (*p && *p != '\n') {
            p++;
        }
    }

    free(buf);
    return root;
}

csilk_json_t*
pico_coding_toml_parse_file(const char* path)
{
    return pico_coding_toml_parse_file_ex(path, false, NULL, NULL, 0);
}
