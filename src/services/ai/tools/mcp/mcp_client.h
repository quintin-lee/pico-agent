#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "csilk/csilk.h"
#include "domain/mcp/entity.h"

/**
 * @file mcp_client.h
 * @brief MCP 远端工具源客户端 (MCP Client) — M2
 *
 * 通过 JSON-RPC 2.0 帧与远端 MCP 服务器通信（streamable-HTTP 或 stdio）。
 * 帧收发复用 csilk_mcp_msg_parse / csilk_mcp_msg_serialize。
 *
 * 传输层：
 *  - HTTP：libcurl 短连接（每次调用独立），请求体 JSON，响应头 Mcp-Session-Id 不持久化
  *  - STDIO：fork+execve 拉起子进程，stdin 写、stdout 读，换行分帧；空闲超时清理
 */

#define MCP_IO_BUFFER_SIZE 4096
#define MCP_MAX_FRAME_SIZE (1 << 20) /* 1 MB */
#define MF_MCP_LLM_TOOL_NAME_MAX 64

/**
 * @brief Format an LLM-API-safe qualified MCP tool name (`^[a-zA-Z0-9_-]{1,64}$`).
 *        Uses `mcp__<serverId>__<sanitizedTool>`, appending `_<fnv32>` hash when > 64 chars.
 */
void mf_mcp_format_qualified_name(int64_t server_id, const char* tool_name, char* out, size_t out_cap);

typedef struct {
    char   buf[MCP_IO_BUFFER_SIZE];
    size_t head;
    size_t tail;
} mcp_io_reader_t;

/** MCP 客户端句柄（每用户每服务器一个，短生命周期，函数内建即拆） */
typedef struct {
    mf_mcp_server_t        server_storage; /* 持有服务器配置深拷贝，防止池缓存后栈指针悬垂 (UAF) */
    const mf_mcp_server_t* server;
    char*                  session_id;     /* HTTP：Mcp-Session-Id；stdio 为 NULL */
    int                    read_fd;        /* stdio：子进程 stdout 读端 */
    int                    write_fd;       /* stdio：子进程 stdin 写端 */
    int                    err_fd;         /* stdio：子进程 stderr 读端；-1 表示无 */
    pid_t                  child_pid;      /* stdio 子进程；0 = http */
    mcp_io_reader_t        framer;         /* 块缓冲读取器 */
    const volatile bool*   cancel_token;   /* 可选协作式取消标志（归还池前必须置 NULL） */
    char                   last_error[1024];
} mf_mcp_client_t;

void mf_mcp_client_set_cancel_token(mf_mcp_client_t* c, const volatile bool* cancel_token);

/**
 * @brief 向远端 MCP 服务器发送 initialize 握手。
 * @return 0 成功, -1 失败（失败原因写入 out_err）
 */
int mf_mcp_client_initialize(mf_mcp_client_t* c, char* out_err, size_t err_sz);

/**
 * @brief 调用远端 tools/list，返回工具 schema 缓存实体数组（调用方负责释放）。
 * @param out_tools  [out] 堆分配的 mf_mcp_server_tool_t* 数组
 * @param out_count  [out] 工具数量
 * @return 0 成功, -1 失败
 */
int mf_mcp_client_list_tools(mf_mcp_client_t*       c,
                             int64_t                server_id,
                             int64_t                user_id,
                             mf_mcp_server_tool_t** out_tools,
                             size_t*                out_count);

/**
 * @brief 调用远端 tools/call，返回结果（堆分配 JSON 字符串，调用方 free）。
 * @param tool_name  远端原始工具名（不带前缀）
 * @param args       工具参数 JSON 字符串
 * @return 结果 JSON 字符串（堆分配，调用方 free），或 NULL（错误写入 out_err）
 */
char* mf_mcp_client_call_tool(
    mf_mcp_client_t* c, const char* tool_name, const char* args_json, char* out_err, size_t err_sz);

/**
 * @brief 发送任意 MCP JSON-RPC 方法请求，返回序列化后的 result JSON 字符串（调用方 free）。
 */
char* mf_mcp_client_request(mf_mcp_client_t*    c,
                            const char*         method,
                            const csilk_json_t* params,
                            char*               out_err,
                            size_t              err_sz);

char* mf_mcp_client_list_resources(mf_mcp_client_t* c, char* out_err, size_t err_sz);

char* mf_mcp_client_read_resource(mf_mcp_client_t* c,
                                  const char*      uri,
                                  char*            out_err,
                                  size_t           err_sz);

/* ---- 句柄生命周期 ---- */

/**
 * @brief 创建一个 MCP 客户端句柄（依据 server 配置；stdio 暂不 spawn，延迟到首帧）
 */
mf_mcp_client_t* mf_mcp_client_new(const mf_mcp_server_t* server);

/**
 * @brief 释放客户端句柄（stdio 子进程 SIGTERM→SIGKILL 双段清理）
 */
void mf_mcp_client_free(mf_mcp_client_t* c);

/**
 * @brief 判定自定义环境变量键名是否在 env_json 黑名单/敏感词拦截范围内
 */
bool mf_mcp_env_key_is_blocked(const char* key);
