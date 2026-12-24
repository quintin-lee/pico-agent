#pragma once

#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#define TM_FLOW_ID      48
#define TM_FLOW_LABEL   96
#define TM_FLOW_EDGE_LBL 64
#define TM_FLOW_MAX_GROUP_STACK 8

typedef struct {
    char id[TM_FLOW_ID];
    char label[TM_FLOW_LABEL];
    char shape;
    int  group;
    int  rank;
    int  x;
    int  y;
    int  w;
    int  h;
    bool has_custom_label;
} tm_flow_node_t;

typedef struct {
    int  from;
    int  to;
    char label[TM_FLOW_EDGE_LBL];
    bool dotted;
    bool thick;
    bool invisible;
    bool skip_rank;
} tm_flow_edge_t;

typedef struct {
    char id[TM_FLOW_ID];
    char title[TM_FLOW_LABEL];
    int  members[TM_MAX_NODES];
    int  member_count;
} tm_flow_group_t;

typedef enum {
    TM_FLOW_TB = 0,
    TM_FLOW_BT,
    TM_FLOW_LR,
    TM_FLOW_RL
} tm_flow_dir_t;

typedef struct {
    tm_flow_node_t  nodes[TM_MAX_NODES];
    int             node_count;
    tm_flow_edge_t  edges[TM_MAX_EDGES];
    int             edge_count;
    tm_flow_group_t groups[TM_MAX_GROUPS];
    int             group_count;
    tm_flow_dir_t   dir;
    int             canvas_w;
    int             canvas_h;
    bool            overflow;
} tm_flow_graph_t;

void tm_flow_parse(const char* src, size_t len, tm_flow_graph_t* g, bool* out_ok);
bool tm_flow_layout(tm_flow_graph_t* g, int max_cols, const tui_theme_t* th,
                    tui_mermaid_result_t* out);
bool tm_flow_draw(const tm_flow_graph_t* g, int max_cols, const tui_theme_t* th,
                  tui_mermaid_result_t* out);
