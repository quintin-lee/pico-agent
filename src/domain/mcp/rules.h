#pragma once

/**
 * @file rules.h
 * @brief MCP server domain business rules (Domain MCP Rules)
 *
 * Pure validation functions with zero external dependencies.
 * Rules align with design doc section 3.6 parameter whitelist.
 */

#include <stdbool.h>

/**
 * @brief Validate an MCP server name
 * Rules: non-empty, length <= 64, only [a-z0-9_-] allowed
 */
bool mf_mcp_rule_validate_name(const char* name);

/**
 * @brief Validate a transport type
 * @param transport "http" or "stdio"; NULL is invalid
 */
bool mf_mcp_rule_validate_transport(const char* transport);

/**
 * @brief Validate the URL of an http transport
 * Rules: must start with http:// or https://; length <= 512;
 *        host must not be private/loopback (localhost/127./10./172.16-31./192.168./::1/0.0.0.0),
 *        unless allow_local=true (corresponding to PICO_AGENT_MCP_ALLOW_LOCAL=1).
 */
bool mf_mcp_rule_validate_url(const char* url, bool allow_local);

/**
 * @brief Validate the command of a stdio transport
 * Rules: length <= 512, forbids shell metacharacters ; & | ` $ > < (to prevent shell injection;
 *        runtime uses execvp directly without a shell, this is defense in depth)
 */
bool mf_mcp_rule_validate_command(const char* command);

/**
 * @brief Validate a timeout parameter
 * Rules: 1000 <= timeout_ms <= 120000
 */
bool mf_mcp_rule_validate_timeout_ms(int timeout_ms);

/**
 * @brief Validate an MCP server credential reference (secret_ref) whitelist
 * Rules: only "MCP_SECRET_" prefix followed by at least one [A-Za-z0-9_] character (total length <= 127)
 */
bool mf_mcp_secret_ref_valid(const char* ref);
