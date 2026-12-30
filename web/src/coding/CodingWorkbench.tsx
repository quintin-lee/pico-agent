import { useState } from 'react';
import { PolicyMcpDrawer } from './drawers/PolicyMcpDrawer';
import { SubagentsDrawer } from './drawers/SubagentsDrawer';
import {
  CheckpointsDrawer,
  GitDiffDrawer,
  ProcessesDrawer,
  SessionsDrawer,
} from './drawers/WorkspaceDrawers';
import { useLocalAgentSession } from './hooks/useLocalAgentSession';
import { WorkbenchComposer } from './components/WorkbenchComposer';
import { WorkbenchHeader } from './components/WorkbenchHeader';
import { WorkbenchTimeline } from './components/WorkbenchTimeline';
import type { SideDrawer, WorkbenchProps } from './workbenchTypes';

export function CodingWorkbench({ onBackToCloud, onToast }: WorkbenchProps) {
  const s = useLocalAgentSession(onToast);
  const [drawer, setDrawer] = useState<SideDrawer>('none');
  const closeDrawer = () => setDrawer('none');

  return (
    <div className="workbench">
      <WorkbenchHeader
        onBackToCloud={onBackToCloud}
        engineReady={s.engineReady}
        connecting={s.connecting}
        running={s.running}
        compacting={s.compacting}
        gitBranch={s.gitBranch}
        bwrapOk={s.bwrapOk}
        trustLevel={s.trustLevel}
        contextPct={s.contextPct}
        contextTokens={s.contextTokens}
        contextWindow={s.contextWindow}
        runningSubagentCount={s.runningSubagentCount}
        workspaceInput={s.workspaceInput}
        onWorkspaceInputChange={s.setWorkspaceInput}
        onApplyWorkspace={(next) => void s.applyWorkspaceSettings(next)}
        onPickDir={() => void s.handlePickDir()}
        sandbox={s.sandbox}
        onSandboxChange={s.setSandbox}
        approval={s.approval}
        onApprovalChange={s.setApproval}
        effort={s.effort}
        onEffortChange={s.setEffort}
        personality={s.personality}
        onPersonalityChange={s.setPersonality}
        webSearch={s.webSearch}
        onWebSearchChange={s.setWebSearch}
        onUpdateRuntimeConfig={(patch) => void s.updateRuntimeConfig(patch)}
        providers={s.providers}
        provider={s.provider}
        model={s.model}
        onModelChange={(p, m) => {
          s.setProvider(p);
          s.setModel(m);
          if (s.engineReady) void s.updateRuntimeConfig({ provider: p, model: m });
        }}
        planSteps={s.planSteps}
        planExplanation={s.planExplanation}
        onClearPlan={() => s.setPlanSteps([])}
        onUndo={() => void s.handleUndo()}
        onOpenCheckpoints={() => setDrawer('checkpoints')}
        onCompact={s.handleCompact}
        onReview={() => void s.handleReview()}
        onOpenSessions={() => setDrawer('sessions')}
        onOpenProcesses={() => setDrawer('processes')}
        onOpenSubagents={() => setDrawer('subagents')}
        onOpenPolicy={() => setDrawer('policy')}
        onOpenDiff={() => setDrawer('diff')}
        onResetSession={() => void s.handleResetSession()}
        onRestart={() => void s.handleRestart()}
      />

      <div className="workbench-body">
        <WorkbenchTimeline
          workspaceRoot={s.workspaceRoot}
          workspaceInput={s.workspaceInput}
          messages={s.messages}
          pendingApproval={s.pendingApproval}
          approvalBusy={s.approvalBusy}
          onApproval={(d, f) => void s.handleApproval(d, f)}
          pendingInput={s.pendingInput}
          inputAnswers={s.inputAnswers}
          inputBusy={s.inputBusy}
          onInputAnswerChange={(qid, val) =>
            s.setInputAnswers((prev) => ({ ...prev, [qid]: val }))
          }
          onSubmitUserInput={s.handleSubmitUserInput}
          retryNotice={s.retryNotice}
          error={s.error}
          lastFailedPrompt={s.lastFailedPrompt}
          running={s.running}
          engineReady={s.engineReady}
          onRetryPrompt={(p) => void s.sendPrompt(p)}
          scrollToBottomSignal={s.scrollToBottomSignal}
        />

        {drawer === 'diff' && (
          <GitDiffDrawer
            gitBranch={s.gitBranch}
            onGitBranchChange={s.setGitBranch}
            refreshSeq={s.gitRefreshSeq}
            onClose={closeDrawer}
            onToast={onToast}
          />
        )}

        {drawer === 'sessions' && (
          <SessionsDrawer
            running={s.running}
            onContextStats={s.setContextStats}
            onMessagesHydrated={s.applyResumedSession}
            onClose={closeDrawer}
            onToast={onToast}
          />
        )}

        {drawer === 'checkpoints' && (
          <CheckpointsDrawer
            engineReady={s.engineReady}
            running={s.running}
            onSyncThread={s.syncThreadFromServer}
            onClose={closeDrawer}
            onToast={onToast}
          />
        )}

        {drawer === 'policy' && (
          <PolicyMcpDrawer
            trustLevel={s.trustLevel}
            onTrustLevelChange={s.setTrustLevel}
            features={s.features}
            onFeaturesChange={s.setFeatures}
            onWebSearchChange={s.setWebSearch}
            onClose={closeDrawer}
            onToast={onToast}
          />
        )}

        {drawer === 'processes' && (
          <ProcessesDrawer onClose={closeDrawer} onToast={onToast} />
        )}

        {drawer === 'subagents' && (
          <SubagentsDrawer
            eventSignal={s.subagentEventSignal}
            onRunningCountChange={s.setRunningSubagentCount}
            onClose={closeDrawer}
            onToast={onToast}
          />
        )}
      </div>

      <WorkbenchComposer
        engineReady={s.engineReady}
        running={s.running}
        onSend={s.sendPrompt}
        onCancel={() => void s.handleCancel()}
        onToast={onToast}
      />
    </div>
  );
}
