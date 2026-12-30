#include "cli/app_server/app_server_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char* method;
    const char* params_schema_name;
    const char* json_schema_body;
} host_schema_entry_t;

static const host_schema_entry_t k_host_schemas[] = {
    {"workspace/hostInfo", "WorkspaceHostInfoParams",
     "{\"type\":\"object\",\"properties\":{}}"},
    {"workspace/project/list", "WorkspaceProjectListParams",
     "{\"type\":\"object\",\"properties\":{}}"},
    {"workspace/project/add", "WorkspaceProjectAddParams",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"path\":{\"type\":\"string\"},\"name\":{\"type\":[\"string\",\"null\"]}}}"},
    {"workspace/project/rename", "WorkspaceProjectRenameParams",
     "{\"type\":\"object\",\"required\":[\"projectId\",\"name\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"}}}"},
    {"workspace/project/touch", "WorkspaceProjectTouchParams",
     "{\"type\":\"object\",\"required\":[\"projectId\"],\"properties\":{\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/project/remove", "WorkspaceProjectRemoveParams",
     "{\"type\":\"object\",\"required\":[\"projectId\"],\"properties\":{\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/threadMeta/get", "WorkspaceThreadMetaGetParams",
     "{\"type\":\"object\",\"required\":[\"connectionId\",\"threadId\"],\"properties\":{\"connectionId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"}}}"},
    {"workspace/threadMeta/list", "WorkspaceThreadMetaListParams",
     "{\"type\":\"object\",\"properties\":{\"connectionId\":{\"type\":[\"string\",\"null\"]},\"cursor\":{\"type\":[\"string\",\"null\"]},\"limit\":{\"type\":[\"integer\",\"null\"]}}}"},
    {"workspace/threadMeta/set", "WorkspaceThreadMetaSetParams",
     "{\"type\":\"object\",\"required\":[\"connectionId\",\"threadId\"],\"properties\":{\"connectionId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"pinned\":{\"type\":\"boolean\"},\"sectionId\":{\"type\":[\"string\",\"null\"]},\"archived\":{\"type\":\"boolean\"},\"lastViewedAt\":{\"type\":\"integer\"},\"sortOrder\":{\"type\":\"integer\"},\"sandboxMode\":{\"type\":\"string\",\"enum\":[\"read-only\",\"workspace-write\",\"danger-full-access\"]},\"approvalPolicy\":{\"type\":\"string\",\"enum\":[\"untrusted\",\"on-request\",\"on-failure\",\"never\"]}}}"},
    {"thread/list", "ThreadListParams",
     "{\"type\":\"object\",\"properties\":{\"connectionId\":{\"type\":[\"string\",\"null\"]},\"projectId\":{\"type\":[\"string\",\"null\"]},\"cwd\":{\"type\":[\"string\",\"null\"]},\"searchTerm\":{\"type\":[\"string\",\"null\"]},\"archived\":{\"type\":\"boolean\"},\"pinned\":{\"type\":[\"boolean\",\"null\"]},\"sectionId\":{\"type\":[\"string\",\"null\"]},\"cursor\":{\"type\":[\"string\",\"null\"]},\"limit\":{\"type\":[\"integer\",\"null\"]}}}"},
    {"thread/start", "ThreadStartParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":[\"string\",\"null\"]},\"cwd\":{\"type\":[\"string\",\"null\"]},\"title\":{\"type\":[\"string\",\"null\"]},\"model\":{\"type\":[\"string\",\"null\"]},\"provider\":{\"type\":[\"string\",\"null\"]},\"sandboxMode\":{\"type\":\"string\"},\"approvalPolicy\":{\"type\":\"string\"}}}"},
    {"thread/resume", "ThreadResumeParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"thread/fork", "ThreadForkParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"name\":{\"type\":[\"string\",\"null\"]}}}"},
    {"thread/archive", "ThreadArchiveParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"thread/unarchive", "ThreadUnarchiveParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"thread/delete", "ThreadDeleteParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"turn/start", "TurnStartParams",
     "{\"type\":\"object\",\"required\":[\"threadId\",\"input\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"input\":{\"type\":\"array\"},\"model\":{\"type\":[\"string\",\"null\"]},\"provider\":{\"type\":[\"string\",\"null\"]},\"reasoningEffort\":{\"type\":[\"string\",\"null\"]},\"personality\":{\"type\":[\"string\",\"null\"],\"enum\":[\"pragmatic\",\"friendly\",\"terse\",null]},\"webSearch\":{\"type\":[\"boolean\",\"null\"]}}}"},
    {"turn/steer", "TurnSteerParams",
     "{\"type\":\"object\",\"required\":[\"threadId\",\"message\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"message\":{\"type\":\"string\"}}}"},
    {"turn/interrupt", "TurnInterruptParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"elicitation/respond", "ElicitationRespondParams",
     "{\"type\":\"object\",\"required\":[\"threadId\",\"request_id\",\"action\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"request_id\":{\"type\":\"string\"},\"action\":{\"type\":\"string\",\"enum\":[\"accept\",\"decline\",\"cancel\"]},\"content\":{}}}"},
    {"workspace/git/diff", "WorkspaceGitDiffParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"cwd\":{\"type\":\"string\"},\"mode\":{\"type\":\"string\",\"enum\":[\"working\",\"staged\",\"unstaged\",\"worktree\"]}}}"},
    {"workspace/git/stage", "WorkspaceGitStageParams",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"unstage\":{\"type\":\"boolean\"}}}"},
    {"workspace/git/discard", "WorkspaceGitDiscardParams",
     "{\"type\":\"object\",\"required\":[\"path\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}}}"},
    {"workspace/worktree/list", "WorkspaceWorktreeListParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"cwd\":{\"type\":\"string\"}}}"},
    {"workspace/worktree/create", "WorkspaceWorktreeCreateParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"baseRef\":{\"type\":\"string\"}}}"},
    {"workspace/worktree/diff", "WorkspaceWorktreeDiffParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}}}"},
    {"workspace/worktree/apply", "WorkspaceWorktreeApplyParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"dryRun\":{\"type\":\"boolean\"}}}"},
    {"workspace/worktree/merge", "WorkspaceWorktreeMergeParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"squash\":{\"type\":\"boolean\"},\"message\":{\"type\":\"string\"},\"deleteAfter\":{\"type\":\"boolean\"}}}"},
    {"workspace/worktree/remove", "WorkspaceWorktreeRemoveParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"force\":{\"type\":\"boolean\"},\"deleteBranch\":{\"type\":\"boolean\"}}}"},
    {"workspace/worktree/clean", "WorkspaceWorktreeCleanParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"force\":{\"type\":\"boolean\"}}}"},
    {"thread/handoff", "ThreadHandoffParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"mode\":{\"type\":\"string\",\"enum\":[\"to-worktree\",\"apply-to-main\",\"merge-to-main\"]},\"name\":{\"type\":\"string\"},\"baseRef\":{\"type\":\"string\"},\"carryChanges\":{\"type\":\"boolean\"},\"dryRun\":{\"type\":\"boolean\"},\"squash\":{\"type\":\"boolean\"},\"message\":{\"type\":\"string\"},\"deleteAfter\":{\"type\":\"boolean\"}}}"},
    {"thread/checkpoints", "ThreadCheckpointsParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"thread/undo", "ThreadUndoParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"}}}"},
    {"thread/rewind", "ThreadRewindParams",
     "{\"type\":\"object\",\"required\":[\"threadId\"],\"properties\":{\"threadId\":{\"type\":\"string\"},\"targetCount\":{\"type\":\"integer\"},\"numTurns\":{\"type\":\"integer\"}}}"},
    {"workspace/terminal/start", "WorkspaceTerminalStartParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"cwd\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"command\":{\"type\":\"string\"},\"cols\":{\"type\":\"integer\"},\"rows\":{\"type\":\"integer\"},\"allowNetwork\":{\"type\":\"boolean\"}}}"},
    {"workspace/terminal/write", "WorkspaceTerminalWriteParams",
     "{\"type\":\"object\",\"required\":[\"terminalId\",\"data\"],\"properties\":{\"terminalId\":{\"type\":\"string\"},\"data\":{\"type\":\"string\"}}}"},
    {"workspace/terminal/poll", "WorkspaceTerminalPollParams",
     "{\"type\":\"object\",\"required\":[\"terminalId\"],\"properties\":{\"terminalId\":{\"type\":\"string\"},\"waitMs\":{\"type\":\"integer\"}}}"},
    {"workspace/terminal/resize", "WorkspaceTerminalResizeParams",
     "{\"type\":\"object\",\"required\":[\"terminalId\",\"cols\",\"rows\"],\"properties\":{\"terminalId\":{\"type\":\"string\"},\"cols\":{\"type\":\"integer\"},\"rows\":{\"type\":\"integer\"}}}"},
    {"workspace/terminal/terminate", "WorkspaceTerminalTerminateParams",
     "{\"type\":\"object\",\"required\":[\"terminalId\"],\"properties\":{\"terminalId\":{\"type\":\"string\"},\"signal\":{\"type\":\"string\",\"enum\":[\"TERM\",\"INT\",\"KILL\"]}}}"},
    {"workspace/terminal/list", "WorkspaceTerminalListParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/pr/status", "WorkspacePrStatusParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"}}}"},
    {"workspace/pr/view", "WorkspacePrViewParams",
     "{\"type\":\"object\",\"required\":[\"number\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"number\":{\"type\":\"integer\"}}}"},
    {"workspace/pr/comment", "WorkspacePrCommentParams",
     "{\"type\":\"object\",\"required\":[\"number\",\"body\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"number\":{\"type\":\"integer\"},\"body\":{\"type\":\"string\"}}}"},
    {"workspace/pr/review", "WorkspacePrReviewParams",
     "{\"type\":\"object\",\"required\":[\"number\",\"event\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"number\":{\"type\":\"integer\"},\"event\":{\"type\":\"string\",\"enum\":[\"approve\",\"comment\",\"request-changes\"]},\"body\":{\"type\":\"string\"}}}"},
    {"workspace/pr/checkout", "WorkspacePrCheckoutParams",
     "{\"type\":\"object\",\"required\":[\"number\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"number\":{\"type\":\"integer\"},\"inWorktree\":{\"type\":\"boolean\"},\"createThread\":{\"type\":\"boolean\"}}}"},
    {"workspace/skills/list", "WorkspaceSkillsListParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"}}}"},
    {"workspace/skills/read", "WorkspaceSkillsReadParams",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"name\":{\"type\":\"string\"},\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"}}}"},
    {"workspace/skills/save", "WorkspaceSkillsSaveParams",
     "{\"type\":\"object\",\"required\":[\"name\",\"content\"],\"properties\":{\"name\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"user\",\"workspace\"]},\"projectId\":{\"type\":\"string\"},\"description\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"},\"displayName\":{\"type\":\"string\"},\"shortDescription\":{\"type\":\"string\"},\"defaultPrompt\":{\"type\":\"string\"},\"allowImplicitInvocation\":{\"type\":\"boolean\"}}}"},
    {"workspace/skills/delete", "WorkspaceSkillsDeleteParams",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"name\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"user\",\"workspace\"]},\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/plugins/list", "WorkspacePluginsListParams",
     "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"category\":{\"type\":\"string\"}}}"},
    {"workspace/plugins/install", "WorkspacePluginsInstallParams",
     "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"sourcePath\":{\"type\":\"string\"}}}"},
    {"workspace/plugins/toggle", "WorkspacePluginsToggleParams",
     "{\"type\":\"object\",\"required\":[\"id\",\"enabled\"],\"properties\":{\"id\":{\"type\":\"string\"},\"enabled\":{\"type\":\"boolean\"}}}"},
    {"workspace/plugins/uninstall", "WorkspacePluginsUninstallParams",
     "{\"type\":\"object\",\"required\":[\"id\"],\"properties\":{\"id\":{\"type\":\"string\"}}}"},
    {"workspace/plugins/trust", "WorkspacePluginsTrustParams",
     "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"plugin\":{\"type\":\"string\"},\"trusted\":{\"type\":\"boolean\"}}}"},
    {"workspace/config/read", "WorkspaceConfigReadParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"}}}"},
    {"workspace/config/update", "WorkspaceConfigUpdateParams",
     "{\"type\":\"object\",\"required\":[\"updates\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"user\",\"workspace\"]},\"updates\":{\"type\":\"object\"}}}"},
    {"workspace/config/trust", "WorkspaceConfigTrustParams",
     "{\"type\":\"object\",\"required\":[\"projectId\",\"trusted\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"trusted\":{\"type\":\"boolean\"}}}"},
    {"workspace/features/update", "WorkspaceFeaturesUpdateParams",
     "{\"type\":\"object\",\"required\":[\"name\",\"enabled\"],\"properties\":{\"name\":{\"type\":\"string\"},\"enabled\":{\"type\":\"boolean\"},\"projectId\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"user\",\"workspace\"]}}}"},
    {"workspace/hooks/list", "WorkspaceHooksListParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/models/list", "WorkspaceModelsListParams",
     "{\"type\":\"object\",\"properties\":{}}"},
    {"workspace/doctor/run", "WorkspaceDoctorRunParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/execPolicy/list", "WorkspaceExecPolicyListParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/execPolicy/add", "WorkspaceExecPolicyAddParams",
     "{\"type\":\"object\",\"required\":[\"prefix\",\"action\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"user\",\"workspace\"]},\"prefix\":{\"type\":\"string\"},\"action\":{\"type\":\"string\",\"enum\":[\"allow\",\"prompt\",\"forbid\"]}}}"},
    {"workspace/execPolicy/remove", "WorkspaceExecPolicyRemoveParams",
     "{\"type\":\"object\",\"required\":[\"prefix\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"user\",\"workspace\"]},\"prefix\":{\"type\":\"string\"}}}"},
    {"workspace/execPolicy/check", "WorkspaceExecPolicyCheckParams",
     "{\"type\":\"object\",\"required\":[\"command\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"command\":{\"type\":\"string\"},\"allowNetwork\":{\"type\":\"boolean\"}}}"},
    {"workspace/mcp/list", "WorkspaceMcpListParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"}}}"},
    {"workspace/mcp/add", "WorkspaceMcpAddParams",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"name\":{\"type\":\"string\"},\"transport\":{\"type\":\"string\",\"enum\":[\"stdio\",\"http\"]},\"command\":{\"type\":\"string\"},\"url\":{\"type\":\"string\"},\"target\":{\"type\":\"string\"},\"args\":{\"type\":\"array\"},\"timeoutMs\":{\"type\":\"integer\"}}}"},
    {"workspace/mcp/remove", "WorkspaceMcpRemoveParams",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"name\":{\"type\":\"string\"}}}"},
    {"workspace/mcp/toggle", "WorkspaceMcpToggleParams",
     "{\"type\":\"object\",\"required\":[\"name\",\"enabled\"],\"properties\":{\"name\":{\"type\":\"string\"},\"enabled\":{\"type\":\"boolean\"}}}"},
    {"workspace/mcp/test", "WorkspaceMcpTestParams",
     "{\"type\":\"object\",\"required\":[\"name\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"}}}"},
    {"workspace/mcp/resources", "WorkspaceMcpResourcesParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"server\":{\"type\":\"string\"}}}"},
    {"workspace/mcp/reload", "WorkspaceMcpReloadParams",
     "{\"type\":\"object\",\"properties\":{}}"},
    {"workspace/memories/list", "WorkspaceMemoriesListParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"includeGlobal\":{\"type\":\"boolean\"}}}"},
    {"workspace/memories/save", "WorkspaceMemoriesSaveParams",
     "{\"type\":\"object\",\"required\":[\"content\"],\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"workspace\",\"global\"]},\"category\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"},\"pinned\":{\"type\":\"boolean\"}}}"},
    {"workspace/memories/delete", "WorkspaceMemoriesDeleteParams",
     "{\"type\":\"object\",\"required\":[\"id\"],\"properties\":{\"id\":{\"type\":\"string\"}}}"},
    {"workspace/memories/clear", "WorkspaceMemoriesClearParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"},\"includeGlobal\":{\"type\":\"boolean\"}}}"},
    {"workspace/suggestions", "WorkspaceSuggestionsParams",
     "{\"type\":\"object\",\"properties\":{\"projectId\":{\"type\":\"string\"},\"threadId\":{\"type\":\"string\"}}}"},
    {NULL, NULL, NULL},
};

void
app_srv_schema_append_host_json(const char* v2_dir, csilk_json_t* one_of)
{
    for (int i = 0; k_host_schemas[i].method; i++) {
        char fp[PATH_MAX + 256];
        snprintf(fp, sizeof(fp), "%s/%s.json", v2_dir, k_host_schemas[i].params_schema_name);
        csilk_json_t* sdoc = csilk_json_parse(k_host_schemas[i].json_schema_body);
        if (sdoc) {
            csilk_json_add_string(sdoc, "$schema", "http://json-schema.org/draft-07/schema#");
            csilk_json_add_string(sdoc, "title", k_host_schemas[i].params_schema_name);
            char* s = csilk_json_serialize(sdoc, NULL);
            if (s) {
                FILE* f = fopen(fp, "wb");
                if (f) {
                    (void)fwrite(s, 1, strlen(s), f);
                    fclose(f);
                }
                free(s);
            }
            csilk_json_free(sdoc);
        }
        csilk_json_t* branch = csilk_json_object();
        csilk_json_add_string(branch, "type", "object");
        csilk_json_t* props = csilk_json_object();
        csilk_json_t* mnode = csilk_json_object();
        csilk_json_t* menum = csilk_json_array();
        csilk_json_array_append(menum, csilk_json_string_new(k_host_schemas[i].method));
        csilk_json_add_array(mnode, "enum", menum);
        csilk_json_add_object(props, "method", mnode);
        csilk_json_t* pnode = csilk_json_object();
        char ref_buf[256];
        snprintf(ref_buf, sizeof(ref_buf), "v2/%s.json", k_host_schemas[i].params_schema_name);
        csilk_json_add_string(pnode, "$ref", ref_buf);
        csilk_json_add_object(props, "params", pnode);
        csilk_json_add_object(branch, "properties", props);
        csilk_json_array_append(one_of, branch);
    }
}

bool
app_srv_schema_append_host_ts(FILE* tfp)
{
    static const char* const k_host_ts[] = {
        "\n// Thread Host mode protocol bindings\n",
        "export type HostSandboxMode = 'read-only' | 'workspace-write' | 'danger-full-access';\n",
        "export type HostApprovalPolicy = 'untrusted' | 'on-request' | 'on-failure' | 'never';\n",
        "export type HostThreadRuntime = 'idle' | 'running' | 'waiting-approval' | 'waiting-input' | 'error';\n",
        "export interface HostProject { id: string; connectionId: string; kind: 'local'; name: string; path: string; addedAt: number; lastOpenedAt: number; sortOrder: number; }\n",
        "export interface HostThreadEntry { connectionId: string; threadId: string; pinned: boolean; sectionId?: string | null; archived: boolean; lastViewedAt?: number; sortOrder: number; sandboxMode?: HostSandboxMode; approvalPolicy?: HostApprovalPolicy; }\n",
        "export interface HostThreadRef { connectionId: string; threadId: string; }\n",
        "export interface HostThread { ref: HostThreadRef; projectId: string; title: string; preview?: string; createdAt: number; updatedAt: number; gitBranch?: string; gitCommit?: string; forkedFrom?: string; model?: string; provider?: string; sandboxMode?: HostSandboxMode; approvalPolicy?: HostApprovalPolicy; pinned: boolean; sectionId?: string | null; archived: boolean; lastViewedAt?: number; runtime: HostThreadRuntime; messageCount?: number; totalTokens?: number; }\n",
        "export interface WorkspaceHostInfoResponse { version: string; home: string; catalogWarnings: string[]; capabilities: Record<string, boolean>; }\n",
        "export interface HostTurnInputText { type: 'text'; text: string; }\n",
        "export interface HostTurnInputLocalImage { type: 'localImage'; path: string; }\n",
        "export type HostTurnInputPart = HostTurnInputText | HostTurnInputLocalImage;\n",
        "export interface HostTurnStartParams { threadId: string; input: HostTurnInputPart[]; model?: string; provider?: string; reasoningEffort?: string; personality?: 'pragmatic' | 'friendly' | 'terse'; webSearch?: boolean; }\n",
        "export interface HostElicitationRespondParams { threadId: string; request_id: string; action: McpServerElicitationAction; content?: unknown; }\n",
        "export interface HostWorktreeInfo { name: string; branch: string; path: string; headCommit: string; baseRepo: string; isMain: boolean; isManaged: boolean; isDetached: boolean; isDirty: boolean; dirtyCount: number; aheadCount: number; behindCount: number; }\n",
        "export interface HostGitDiffResponse { cwd: string; branch: string; status: string; diff: string; mode: 'working' | 'staged' | 'unstaged' | 'worktree'; isWorktree: boolean; truncated: boolean; }\n",
        "export interface HostTerminalInfo { terminalId: string; projectId: string; cwd: string; title: string; running: boolean; exitCode: number; createdAt: number; }\n",
        "export interface HostCheckpointInfo { index: number; label: string; file_count: number; history_len_before: number; }\n",
        "export type HostPrReviewEvent = 'approve' | 'comment' | 'request-changes';\n",
        "export interface HostSkillMeta { name: string; description: string; displayName: string; shortDescription: string; defaultPrompt: string; allowImplicitInvocation: boolean; path: string; source: string; editable: boolean; }\n",
        "export interface HostPluginInfo { id: string; name: string; version: string; category: string; description: string; author: string; source: 'builtin' | 'local'; installed: boolean; enabled: boolean; installedAt?: number; skills: string[]; sourcePath?: string; }\n",
        "export interface HostMemoryEntry { id: string; scope: 'workspace' | 'global'; workspaceRoot: string; category: string; content: string; pinned: boolean; createdAt: number; updatedAt: number; }\n",
        "export interface HostSuggestionItem { id: string; kind: 'action' | 'prompt' | 'skill'; title: string; subtitle: string; action?: string; prompt?: string; skillName?: string; }\n",
        NULL,
    };
    for (int i = 0; k_host_ts[i]; i++) {
        size_t l = strlen(k_host_ts[i]);
        if (fwrite(k_host_ts[i], 1, l, tfp) != l) {
            return false;
        }
    }
    return true;
}
