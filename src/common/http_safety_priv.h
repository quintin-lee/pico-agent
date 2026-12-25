#pragma once

#include <stdbool.h>
#include <stddef.h>

bool http_safety_priv_extract_host_and_port(
    const char* url, char* host_out, size_t host_cap, char* port_out, size_t port_cap);
