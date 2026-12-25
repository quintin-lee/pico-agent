#pragma once

#include "cli/app_server/app_server_priv.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool app_server_transport_priv_ws_write_all(int fd, const uint8_t* buf, size_t n);
int  app_server_transport_priv_ws_send_frame(int            fd,
                                             uint8_t        opcode,
                                             const uint8_t* payload,
                                             size_t         len,
                                             bool           mask_frame);
bool app_server_transport_priv_ws_parse_host_port(const char* host_port,
                                                  char*       out_host,
                                                  size_t      hcap,
                                                  int*        out_port);

int app_server_transport_priv_ws_client_connect(const char* host_port, const char* token_env);
int app_server_transport_priv_ws_send_json_masked(int fd, const csilk_json_t* obj);
int app_server_transport_priv_remote_ws_turn(int         ws_fd,
                                             int*        seq,
                                             const char* model,
                                             const char* prompt,
                                             bool        json_out,
                                             char**      out_last_msg);
