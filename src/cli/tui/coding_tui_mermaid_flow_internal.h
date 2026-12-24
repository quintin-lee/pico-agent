#pragma once

#include "cli/tui/coding_tui_mermaid_flow.h"

void tm_flow_parse_dir(const char* p, tm_flow_dir_t* dir);
int  tm_flow_add_group(tm_flow_graph_t* g, const char* id, const char* title);
int  tm_flow_add_node(tm_flow_graph_t* g, const char* id, const char* label, char shape,
                      bool custom, const int* stack, int depth);
void tm_flow_clean_label(const char* src, size_t len, char* dst, size_t cap);
bool tm_flow_parse_node(const char** pp, char* id, size_t id_cap, char* label,
                        size_t label_cap, char* shape, bool* custom);
bool tm_flow_parse_edge(const char** pp, char* label, size_t label_cap, bool* dotted,
                        bool* thick, bool* invisible);
void tm_flow_add_edge(tm_flow_graph_t* g, int from, int to, const char* label, bool dotted,
                      bool thick, bool invisible);
