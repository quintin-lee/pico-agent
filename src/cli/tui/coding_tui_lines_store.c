#include "cli/tui/coding_tui_priv.h"

#include <stdlib.h>

void
vl_push_owned_ex(vlines_t* vl, char* s, bool soft_wrapped, uint16_t prefix_cols)
{
    if (vl->count >= vl->cap) {
        size_t   ncap = (vl->cap == 0) ? 128 : vl->cap * 2;
        vline_t* ni = (vline_t*)realloc(vl->items, ncap * sizeof(vline_t));
        if (!ni) {
            free(s);
            return;
        }
        vl->items = ni;
        vl->cap = ncap;
    }
    vl->items[vl->count].text = s;
    vl->items[vl->count].soft_wrapped = soft_wrapped;
    vl->items[vl->count].prefix_cols = prefix_cols;
    vl->count++;
}

void
vl_push_owned(vlines_t* vl, char* s)
{
    vl_push_owned_ex(vl, s, false, 0);
}

void
vl_free(vlines_t* vl)
{
    for (size_t i = 0; i < vl->count; i++) {
        free(vl->items[i].text);
    }
    free(vl->items);
    vl->items = NULL;
    vl->count = 0;
    vl->cap = 0;
}
