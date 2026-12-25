#include "cli/app_server/app_server_priv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int
ensure_dir_p(const char* path)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) {
        return -1;
    }
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    return (mkdir(tmp, 0755) == 0 || errno == EEXIST) ? 0 : -1;
}

static int
write_text_file(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    if (!fp) {
        return -1;
    }
    size_t len = strlen(content);
    bool   ok = (fwrite(content, 1, len, fp) == len);
    if (fclose(fp) != 0) {
        ok = false;
    }
    return ok ? 0 : -1;
}

static const char*
parse_out_dir(int argc, char** argv)
{
    const char* out_dir = NULL;
    for (int i = 0; i < argc; i++) {
        if ((strcmp(argv[i], "--out") == 0 || strcmp(argv[i], "-o") == 0) && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            return NULL;
        }
    }
    return out_dir;
}

typedef struct {
    const char* method;
    const char* params_schema_name;
    const char* response_schema_name;
    const char* json_schema_body;
} schema_entry_t;

static const schema_entry_t k_v2_schemas[] = {
    {"fs/readFile", "FsReadFileParams", "FsReadFileResponse",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\"}}}"},
    {"fs/writeFile", "FsWriteFileParams", "FsWriteFileResponse",
     "{\"type\":\"object\",\"required\":[\"path\",\"dataBase64\"],\"properties\":{\"path\":{\"type\":\"string\"},\"dataBase64\":{\"type\":\"string\"}}}"},
    {"fs/readDirectory", "FsReadDirectoryParams", "FsReadDirectoryResponse",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\"}}}"},
    {"fs/createDirectory", "FsCreateDirectoryParams", "FsCreateDirectoryResponse",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\"},\"recursive\":{\"type\":[\"boolean\",\"null\"]}}}"},
    {"fs/createUniqueDirectory", "FsCreateUniqueDirectoryParams", "FsCreateUniqueDirectoryResponse",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\"},\"subdirectories\":{\"type\":[\"array\",\"null\"],\"items\":{\"type\":\"string\"}}}}"},
    {"fs/getMetadata", "FsGetMetadataParams", "FsGetMetadataResponse",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\"}}}"},
    {"fs/remove", "FsRemoveParams", "FsRemoveResponse",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\"},\"recursive\":{\"type\":[\"boolean\",\"null\"]},\"force\":{\"type\":[\"boolean\",\"null\"]}}}"},
    {"fs/copy", "FsCopyParams", "FsCopyResponse",
     "{\"type\":\"object\",\"required\":[\"sourcePath\",\"destinationPath\"],\"properties\":{\"sourcePath\":{\"type\":\"string\"},\"destinationPath\":{\"type\":\"string\"},\"recursive\":{\"type\":\"boolean\"}}}"},
    {"fs/watch", "FsWatchParams", "FsWatchResponse",
     "{\"type\":\"object\",\"required\":[\"path\",\"watchId\"],\"properties\":{\"path\":{\"type\":\"string\"},\"watchId\":{\"type\":\"string\"}}}"},
    {"fs/unwatch", "FsUnwatchParams", "FsUnwatchResponse",
     "{\"type\":\"object\",\"required\":[\"watchId\"],\"properties\":{\"watchId\":{\"type\":\"string\"}}}"},
    {"config/read", "ConfigReadParams", "ConfigReadResponse",
     "{\"type\":\"object\",\"properties\":{\"cwd\":{\"type\":[\"string\",\"null\"]},\"includeLayers\":{\"type\":\"boolean\"},\"excludeOrigins\":{\"type\":[\"boolean\",\"null\"]}}}"},
    {"config/value/write", "ConfigValueWriteParams", "ConfigWriteResponse",
     "{\"type\":\"object\",\"required\":[\"keyPath\",\"mergeStrategy\",\"value\"],\"properties\":{\"keyPath\":{\"type\":\"string\"},\"mergeStrategy\":{\"type\":\"string\",\"enum\":[\"replace\",\"upsert\"]},\"value\":{},\"filePath\":{\"type\":[\"string\",\"null\"]},\"expectedVersion\":{\"type\":[\"string\",\"null\"]}}}"},
    {"config/batchWrite", "ConfigBatchWriteParams", "ConfigWriteResponse",
     "{\"type\":\"object\",\"required\":[\"edits\"],\"properties\":{\"edits\":{\"type\":\"array\"},\"filePath\":{\"type\":[\"string\",\"null\"]},\"expectedVersion\":{\"type\":[\"string\",\"null\"]},\"reloadUserConfig\":{\"type\":\"boolean\"}}}"},
    {"config/mcpServer/reload", "ConfigMcpServerReloadParams", "ConfigMcpServerReloadResponse",
     "{\"type\":\"object\",\"properties\":{}}"},
    {"configRequirements/read", "ConfigRequirementsReadParams", "ConfigRequirementsReadResponse",
     "{\"type\":\"object\",\"properties\":{}}"},
    {"thread/attachment/add", "ThreadAttachmentAddParams", "ThreadAttachmentAddResponse",
     "{\"type\":\"object\",\"required\":[\"threadId\",\"attachmentType\",\"identityKey\",\"payload\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"attachmentType\":{\"type\":\"string\"},\"identityKey\":{\"type\":\"string\"},\"payload\":{}}}"},
    {"thread/attachment/list", "ThreadAttachmentListParams", "ThreadAttachmentListResponse",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"cursor\":{\"type\":[\"string\",\"null\"]},\"limit\":{\"type\":[\"integer\",\"null\"]}}}"},
    {"thread/attachment/remove", "ThreadAttachmentRemoveParams", "ThreadAttachmentRemoveResponse",
     "{\"type\":\"object\",\"required\":[\"threadId\",\"attachmentType\",\"identityKey\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"attachmentType\":{\"type\":\"string\"},\"identityKey\":{\"type\":\"string\"}}}"},
    {"thread/attachmentOwner/list", "ThreadAttachmentOwnerListParams", "ThreadAttachmentOwnerListResponse",
     "{\"type\":\"object\",\"required\":[\"attachmentType\",\"identityKey\"],\"properties\":{\"attachmentType\":{\"type\":\"string\"},\"identityKey\":{\"type\":\"string\"},\"cursor\":{\"type\":[\"string\",\"null\"]},\"limit\":{\"type\":[\"integer\",\"null\"]}}}"},
    {"threadSection/list", "ThreadSectionListParams", "ThreadSectionListResponse",
     "{\"type\":\"object\",\"properties\":{\"cursor\":{\"type\":[\"string\",\"null\"]},\"limit\":{\"type\":[\"integer\",\"null\"]}}}"},
    {"threadSection/create", "ThreadSectionCreateParams", "ThreadSectionCreateResponse",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"name\":{\"type\":\"string\"},\"appearance\":{\"type\":[\"object\",\"null\"]}}}"},
    {"threadSection/update", "ThreadSectionUpdateParams", "ThreadSectionUpdateResponse",
     "{\"type\":\"object\",\"required\":[\"sectionId\",\"name\"],\"properties\":{\"sectionId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"appearance\":{\"type\":[\"object\",\"null\"]}}}"},
    {"threadSection/delete", "ThreadSectionDeleteParams", "ThreadSectionDeleteResponse",
     "{\"type\":\"object\",\"required\":[\"sectionId\"],\"properties\":{\"sectionId\":{\"type\":\"string\"}}}"},
    {"thread/section/move", "ThreadSectionMoveParams", "ThreadSectionMoveResponse",
     "{\"type\":\"object\",\"required\":[\"threadId\",\"sectionId\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"sectionId\":{\"type\":[\"string\",\"null\"]},\"beforeThreadId\":{\"type\":[\"string\",\"null\"]}}}"},
    {"thread/goal/get", "ThreadGoalGetParams", "ThreadGoalGetResponse",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"thread/goal/set", "ThreadGoalSetParams", "ThreadGoalSetResponse",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"objective\":{\"type\":[\"string\",\"null\"]},\"status\":{\"type\":[\"string\",\"null\"],\"enum\":[\"active\",\"paused\",\"blocked\",\"usageLimited\",\"budgetLimited\",\"complete\",null]},\"tokenBudget\":{\"type\":[\"integer\",\"null\"]}}}"},
    {"thread/goal/clear", "ThreadGoalClearParams", "ThreadGoalClearResponse",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"mcpServer/tool/call", "McpServerToolCallParams", "McpServerToolCallResponse",
     "{\"type\":\"object\",\"required\":[\"server\",\"tool\"],\"properties\":{\"server\":{\"type\":\"string\"},\"tool\":{\"type\":\"string\"},\"threadId\":{\"type\":[\"string\",\"null\"]},\"arguments\":{}}}"},
    {"mcpServer/resource/read", "McpResourceReadParams", "McpResourceReadResponse",
     "{\"type\":\"object\",\"required\":[\"server\",\"uri\"],\"properties\":{\"server\":{\"type\":\"string\"},\"uri\":{\"type\":\"string\"},\"threadId\":{\"type\":[\"string\",\"null\"]},\"originCallId\":{\"type\":[\"string\",\"null\"]}}}"},
    {"mcpServerStatus/list", "ListMcpServerStatusParams", "ListMcpServerStatusResponse",
     "{\"type\":\"object\",\"properties\":{\"cursor\":{\"type\":[\"string\",\"null\"]},\"limit\":{\"type\":[\"integer\",\"null\"]}}}"},
    {"mcpServer/oauth/login", "McpServerOauthLoginParams", "McpServerOauthLoginResponse",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"name\":{\"type\":\"string\"},\"scopes\":{\"type\":[\"array\",\"null\"],\"items\":{\"type\":\"string\"}},\"timeoutSecs\":{\"type\":[\"integer\",\"null\"]},\"clientRegistration\":{\"type\":[\"string\",\"null\"]},\"threadId\":{\"type\":[\"string\",\"null\"]}}}"},
    {"command/exec", "CommandExecParams", "CommandExecResponse",
     "{\"type\":\"object\",\"required\":[\"command\"],\"properties\":{\"command\":{\"type\":\"string\"},\"cwd\":{\"type\":[\"string\",\"null\"]},\"tty\":{\"type\":\"boolean\"},\"cols\":{\"type\":\"integer\"},\"rows\":{\"type\":\"integer\"},\"timeout_ms\":{\"type\":\"integer\"}}}"},
    {"command/exec/write", "CommandExecWriteParams", "CommandExecWriteResponse",
     "{\"type\":\"object\",\"required\":[\"processId\"],\"properties\":{\"processId\":{\"type\":\"string\"},\"chars\":{\"type\":[\"string\",\"null\"]},\"deltaBase64\":{\"type\":[\"string\",\"null\"]},\"yield_time_ms\":{\"type\":\"integer\"}}}"},
    {"command/exec/resize", "CommandExecResizeParams", "CommandExecResizeResponse",
     "{\"type\":\"object\",\"required\":[\"processId\"],\"properties\":{\"processId\":{\"type\":\"string\"},\"cols\":{\"type\":\"integer\"},\"rows\":{\"type\":\"integer\"},\"size\":{\"type\":\"object\"}}}"},
    {"command/exec/terminate", "CommandExecTerminateParams", "CommandExecTerminateResponse",
     "{\"type\":\"object\",\"required\":[\"processId\"],\"properties\":{\"processId\":{\"type\":\"string\"},\"signal\":{\"type\":[\"string\",\"null\"]}}}"},
    {"thread/read", "ThreadReadParams", "ThreadReadResponse",
     "{\"type\":\"object\",\"properties\":{\"threadId\":{\"type\":[\"string\",\"null\"]},\"includeTurns\":{\"type\":\"boolean\"}}}"},
    {"thread/name/set", "ThreadNameSetParams", "ThreadNameSetResponse",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"threadId\":{\"type\":[\"string\",\"null\"]},\"name\":{\"type\":\"string\"}}}"},
    {"account/read", "AccountReadParams", "AccountReadResponse",
     "{\"type\":\"object\",\"properties\":{}}"},
    {NULL, NULL, NULL, NULL},
};

int
app_srv_run_generate_json_schema(int argc, char** argv)
{
    const char* out_dir = parse_out_dir(argc, argv);
    if (!out_dir || !out_dir[0]) {
        fprintf(stderr, "Usage: pico-agent app-server generate-json-schema [--experimental] --out <DIR>\n");
        return 1;
    }
    char v2_dir[PATH_MAX];
    snprintf(v2_dir, sizeof(v2_dir), "%s/v2", out_dir);
    if (ensure_dir_p(out_dir) != 0 || ensure_dir_p(v2_dir) != 0) {
        fprintf(stderr, "failed to create schema output directory: %s\n", out_dir);
        return 1;
    }

    csilk_json_t* client_req = csilk_json_object();
    csilk_json_add_string(client_req, "$schema", "http://json-schema.org/draft-07/schema#");
    csilk_json_add_string(client_req, "title", "ClientRequest");
    csilk_json_t* one_of = csilk_json_array();

    for (int i = 0; k_v2_schemas[i].method; i++) {
        char fp[PATH_MAX + 256];
        snprintf(fp, sizeof(fp), "%s/%s.json", v2_dir, k_v2_schemas[i].params_schema_name);
        csilk_json_t* sdoc = csilk_json_parse(k_v2_schemas[i].json_schema_body);
        if (sdoc) {
            csilk_json_add_string(sdoc, "$schema", "http://json-schema.org/draft-07/schema#");
            csilk_json_add_string(sdoc, "title", k_v2_schemas[i].params_schema_name);
            char* s = csilk_json_serialize(sdoc, NULL);
            if (s) {
                (void)write_text_file(fp, s);
                free(s);
            }
            csilk_json_free(sdoc);
        }
        csilk_json_t* branch = csilk_json_object();
        csilk_json_add_string(branch, "type", "object");
        csilk_json_t* props = csilk_json_object();
        csilk_json_t* mnode = csilk_json_object();
        csilk_json_t* menum = csilk_json_array();
        csilk_json_array_append(menum, csilk_json_string_new(k_v2_schemas[i].method));
        csilk_json_add_array(mnode, "enum", menum);
        csilk_json_add_object(props, "method", mnode);
        csilk_json_t* pnode = csilk_json_object();
        char ref_buf[256];
        snprintf(ref_buf, sizeof(ref_buf), "v2/%s.json", k_v2_schemas[i].params_schema_name);
        csilk_json_add_string(pnode, "$ref", ref_buf);
        csilk_json_add_object(props, "params", pnode);
        csilk_json_add_object(branch, "properties", props);
        csilk_json_array_append(one_of, branch);
    }
    app_srv_schema_append_host_json(v2_dir, one_of);
    csilk_json_add_array(client_req, "oneOf", one_of);
    char  cr_path[PATH_MAX];
    char* cr_str = csilk_json_serialize(client_req, NULL);
    csilk_json_free(client_req);
    snprintf(cr_path, sizeof(cr_path), "%s/ClientRequest.json", out_dir);
    if (cr_str) {
        (void)write_text_file(cr_path, cr_str);
        free(cr_str);
    }

    const char* srv_req =
        "{\"$schema\":\"http://json-schema.org/draft-07/schema#\",\"title\":\"ServerRequest\","
        "\"oneOf\":["
        "{\"type\":\"object\",\"properties\":{\"method\":{\"enum\":[\"mcpServer/elicitation/request\"]},\"params\":{\"$ref\":\"McpServerElicitationRequestParams.json\"}}}"
        "]}";
    snprintf(cr_path, sizeof(cr_path), "%s/ServerRequest.json", out_dir);
    (void)write_text_file(cr_path, srv_req);

    const char* elicit_params =
        "{\"$schema\":\"http://json-schema.org/draft-07/schema#\",\"title\":\"McpServerElicitationRequestParams\","
        "\"type\":\"object\",\"required\":[\"serverName\",\"threadId\"],"
        "\"properties\":{\"serverName\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},"
        "\"message\":{\"type\":\"string\"},\"requestedSchema\":{\"type\":\"object\"}}}";
    snprintf(cr_path, sizeof(cr_path), "%s/McpServerElicitationRequestParams.json", out_dir);
    (void)write_text_file(cr_path, elicit_params);

    const char* srv_notif =
        "{\"$schema\":\"http://json-schema.org/draft-07/schema#\",\"title\":\"ServerNotification\","
        "\"oneOf\":["
        "{\"properties\":{\"method\":{\"enum\":[\"fs/changed\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"thread/attachment/updated\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"thread/section/changed\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"thread/goal/updated\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"thread/goal/cleared\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"mcpServer/oauthLogin/completed\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"mcpServer/startupStatus/updated\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"thread/started\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"thread/updated\"]}}},"
        "{\"properties\":{\"method\":{\"enum\":[\"thread/archived\"]}}}"
        "]}";
    snprintf(cr_path, sizeof(cr_path), "%s/ServerNotification.json", out_dir);
    (void)write_text_file(cr_path, srv_notif);

    printf("Generated JSON Schema v2 bundle in %s\n", out_dir);
    return 0;
}

int
app_srv_run_generate_ts(int argc, char** argv)
{
    const char* out_dir = parse_out_dir(argc, argv);
    if (!out_dir || !out_dir[0]) {
        fprintf(stderr, "Usage: pico-agent app-server generate-ts [--experimental] --out <DIR>\n");
        return 1;
    }
    if (ensure_dir_p(out_dir) != 0) {
        fprintf(stderr, "failed to create TS output directory: %s\n", out_dir);
        return 1;
    }
    static const char* const k_ts_lines[] = {
        "// Auto-generated by `pico-agent app-server generate-ts`\n",
        "// Codex app-server v2 compatible TypeScript bindings\n\n",
        "export type MergeStrategy = 'replace' | 'upsert';\n",
        "export type ConfigWriteStatus = 'ok' | 'okOverridden';\n",
        "export type ThreadGoalStatus = 'active' | 'paused' | 'blocked' | 'usageLimited' | 'budgetLimited' | 'complete';\n",
        "export type McpServerElicitationAction = 'accept' | 'decline' | 'cancel';\n\n",
        "export interface FsReadFileParams { path: string; }\n",
        "export interface FsReadFileResponse { dataBase64: string; }\n",
        "export interface FsWriteFileParams { path: string; dataBase64: string; }\n",
        "export interface FsReadDirectoryEntry { fileName: string; isDirectory: boolean; isFile: boolean; }\n",
        "export interface FsReadDirectoryParams { path: string; }\n",
        "export interface FsReadDirectoryResponse { entries: FsReadDirectoryEntry[]; }\n",
        "export interface FsCreateDirectoryParams { path: string; recursive?: boolean | null; }\n",
        "export interface FsCreateUniqueDirectoryParams { path: string; resolveSymlinksThrough?: string | null; subdirectories?: string[] | null; }\n",
        "export interface FsCreateUniqueDirectoryResponse { path: string; subdirectoriesCreated: boolean; }\n",
        "export interface FsGetMetadataParams { path: string; }\n",
        "export interface FsGetMetadataResponse { isDirectory: boolean; isFile: boolean; isSymlink: boolean; createdAtMs: number; modifiedAtMs: number; sizeBytes: number | null; }\n",
        "export interface FsRemoveParams { path: string; recursive?: boolean | null; force?: boolean | null; }\n",
        "export interface FsCopyParams { sourcePath: string; destinationPath: string; recursive?: boolean; }\n",
        "export interface FsWatchParams { path: string; watchId: string; }\n",
        "export interface FsWatchResponse { path: string; }\n",
        "export interface FsUnwatchParams { watchId: string; }\n",
        "export interface FsChangedNotification { watchId: string; changedPaths: string[]; }\n\n",
        "export interface ConfigValueWriteParams { keyPath: string; value: unknown; mergeStrategy: MergeStrategy; filePath?: string | null; expectedVersion?: string | null; }\n",
        "export interface ConfigEdit { keyPath: string; value: unknown; mergeStrategy: MergeStrategy; }\n",
        "export interface ConfigBatchWriteParams { edits: ConfigEdit[]; filePath?: string | null; expectedVersion?: string | null; reloadUserConfig?: boolean; }\n",
        "export interface ConfigWriteResponse { filePath: string; status: ConfigWriteStatus; version: string; }\n",
        "export interface ConfigRequirementsReadResponse { requirements: unknown | null; supportsIndependentSpeedModes: boolean; }\n\n",
        "export interface ThreadAttachment { id: string; attachmentType: string; identityKey: string; payload: unknown; createdAt: number; }\n",
        "export interface ThreadAttachmentAddParams { threadId: string; attachmentType: string; identityKey: string; payload: unknown; }\n",
        "export interface ThreadAttachmentAddResponse { attachment: ThreadAttachment; outcome: 'created' | 'existing'; }\n",
        "export interface ThreadAttachmentListParams { threadId: string; cursor?: string | null; limit?: number | null; }\n",
        "export interface ThreadAttachmentListResponse { data: ThreadAttachment[]; nextCursor: string | null; }\n",
        "export interface ThreadAttachmentRemoveParams { threadId: string; attachmentType: string; identityKey: string; }\n",
        "export interface ThreadAttachmentOwnerListParams { attachmentType: string; identityKey: string; archived?: boolean | null; cursor?: string | null; limit?: number | null; }\n",
        "export interface ThreadAttachmentOwnerListResponse { data: string[]; nextCursor: string | null; }\n\n",
        "export interface ThreadSectionAppearance { color?: string | null; icon?: string | null; }\n",
        "export interface ThreadSection { id: string; name: string; appearance?: ThreadSectionAppearance | null; }\n",
        "export interface ThreadSectionListResponse { data: ThreadSection[]; nextCursor: string | null; }\n",
        "export interface ThreadSectionCreateParams { name: string; appearance?: ThreadSectionAppearance | null; }\n",
        "export interface ThreadSectionUpdateParams { sectionId: string; name: string; appearance?: ThreadSectionAppearance | null; }\n",
        "export interface ThreadSectionMoveParams { threadId: string; sectionId: string | null; beforeThreadId?: string | null; }\n\n",
        "export interface ThreadGoal { threadId: string; objective: string; status: ThreadGoalStatus; tokenBudget?: number | null; tokensUsed: number; timeUsedSeconds: number; createdAt: number; updatedAt: number; }\n",
        "export interface ThreadGoalSetParams { threadId: string; objective?: string | null; status?: ThreadGoalStatus | null; tokenBudget?: number | null; }\n",
        "export interface ThreadGoalGetResponse { goal: ThreadGoal | null; }\n",
        "export interface ThreadGoalClearResponse { cleared: boolean; }\n\n",
        "export interface McpServerToolCallParams { server: string; tool: string; threadId?: string; arguments?: unknown; }\n",
        "export interface McpServerToolCallResponse { content: unknown[]; isError?: boolean | null; structuredContent?: unknown; }\n",
        "export interface McpResourceReadParams { server: string; uri: string; threadId?: string | null; originCallId?: string | null; }\n",
        "export interface McpResourceReadResponse { contents: unknown[]; originCallId?: string | null; }\n",
        "export interface McpServerStatusEntry { name: string; transport: string; enabled: boolean; lazyStartup: boolean; startupState: string; authStatus: string; toolCount: number; error?: string; }\n",
        "export interface ListMcpServerStatusResponse { data: McpServerStatusEntry[]; nextCursor: string | null; }\n",
        "export interface McpServerOauthLoginParams { name: string; scopes?: string[] | null; timeoutSecs?: number | null; clientRegistration?: string | null; threadId?: string | null; }\n",
        "export interface McpServerOauthLoginResponse { authorizationUrl: string; loginId: string | null; }\n",
        "export interface McpServerOauthLoginCompletedNotification { name: string; success: boolean; loginId?: string | null; threadId?: string | null; error?: string | null; }\n",
        "export interface McpServerElicitationRequestParams { serverName: string; threadId: string; turnId?: string | null; message?: string; requestedSchema?: Record<string, unknown>; }\n",
        "export interface McpServerElicitationRequestResponse { action: McpServerElicitationAction; content?: unknown; }\n\n",
        "export interface CommandExecParams { command: string; cwd?: string | null; tty?: boolean; cols?: number; rows?: number; timeout_ms?: number; }\n",
        "export interface CommandExecWriteParams { processId: string; chars?: string | null; deltaBase64?: string | null; yield_time_ms?: number; }\n",
        "export interface CommandExecResizeParams { processId: string; cols?: number; rows?: number; size?: { cols: number; rows: number }; }\n",
        "export interface CommandExecTerminateParams { processId: string; signal?: string | null; }\n",
        "export interface ThreadReadParams { threadId?: string | null; includeTurns?: boolean; }\n",
        "export interface ThreadNameSetParams { threadId?: string | null; name: string; }\n",
        "export interface AccountReadResponse { account: { authenticated: boolean; authMode: string; provider: string; model: string }; requiresOpenaiAuth: boolean; }\n",
        "export interface TurnSegmentNotification { session_id: string; segment: number; max_segments: number; next_segment: number; segment_iterations: number; iterations: number; total_tokens: number; elapsed_ms: number; }\n",
        "export interface TurnDoneNotification { session_id: string; finish_reason: string; iterations: number; tool_calls: number; total_tokens: number; prompt_tokens: number; completion_tokens: number; cached_tokens: number; reasoning_tokens: number; cost_usd: number; response_id?: string; last_prompt_tokens: number; context_tokens: number; context_window: number; context_pct: number; elapsed_ms: number; segments_used: number; max_segments: number; budget_reason: string; }\n",
        NULL,
    };

    char fp[PATH_MAX + 64];
    snprintf(fp, sizeof(fp), "%s/appServerProtocol.ts", out_dir);
    FILE* tfp = fopen(fp, "wb");
    if (!tfp) {
        fprintf(stderr, "failed to write %s\n", fp);
        return 1;
    }
    bool wok = true;
    for (int i = 0; k_ts_lines[i]; i++) {
        size_t l = strlen(k_ts_lines[i]);
        if (fwrite(k_ts_lines[i], 1, l, tfp) != l) {
            wok = false;
            break;
        }
    }
    if (wok && !app_srv_schema_append_host_ts(tfp)) {
        wok = false;
    }
    if (fclose(tfp) != 0) wok = false;
    if (!wok) {
        fprintf(stderr, "failed to write %s\n", fp);
        return 1;
    }
    printf("Generated TypeScript bindings in %s\n", fp);
    return 0;
}
