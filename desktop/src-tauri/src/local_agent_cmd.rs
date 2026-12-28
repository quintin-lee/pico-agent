use std::sync::Arc;
use std::time::Duration;
use tauri::Manager;

use crate::local_agent::{
    send_rpc_inner, local_agent_start_sync, LocalAgentState, LocalAgentStatus,
};

#[tauri::command]
pub(crate) fn local_agent_status(state: tauri::State<'_, LocalAgentState>) -> LocalAgentStatus {
    let Ok(inner) = state.inner.lock() else {
        return LocalAgentStatus {
            running: false,
            binary_path: String::new(),
            cwd: String::new(),
            sandbox_mode: "workspace-write".to_string(),
            approval_policy: "on-request".to_string(),
        };
    };
    LocalAgentStatus {
        running: inner.child.is_some(),
        binary_path: inner.binary_path.clone(),
        cwd: inner.cwd.clone(),
        sandbox_mode: inner.sandbox_mode.clone(),
        approval_policy: inner.approval_policy.clone(),
    }
}

#[tauri::command]
pub(crate) async fn local_agent_start(
    app: tauri::AppHandle,
    state: tauri::State<'_, LocalAgentState>,
    cwd: Option<String>,
    sandbox: Option<String>,
    approval: Option<String>,
) -> Result<serde_json::Value, String> {
    let state_arc = Arc::clone(&state.inner);
    let lifecycle_arc = Arc::clone(&state.lifecycle);
    tauri::async_runtime::spawn_blocking(move || {
        local_agent_start_sync(app, state_arc, lifecycle_arc, cwd, sandbox, approval)
    })
    .await
    .map_err(|e| format!("Failed to join start task: {e}"))?
}

#[tauri::command]
pub(crate) async fn local_agent_stop(
    state: tauri::State<'_, LocalAgentState>,
) -> Result<(), String> {
    let state_arc = Arc::clone(&state.inner);
    let lifecycle_arc = Arc::clone(&state.lifecycle);
    tauri::async_runtime::spawn_blocking(move || {
        let _life = lifecycle_arc.lock().map_err(|_| "lifecycle lock poisoned".to_string())?;
        let detached = {
            let mut inner = state_arc
                .lock()
                .map_err(|_| "state lock poisoned".to_string())?;
            LocalAgentState::detach_for_stop(&mut inner)
        };
        LocalAgentState::terminate_detached(detached.0, detached.1);
        Ok(())
    })
    .await
    .map_err(|e| format!("Failed to join stop task: {e}"))?
}

#[tauri::command]
pub(crate) async fn local_agent_rpc(
    app: tauri::AppHandle,
    state: tauri::State<'_, LocalAgentState>,
    method: String,
    params: Option<serde_json::Value>,
) -> Result<serde_json::Value, String> {
    let state_arc = Arc::clone(&state.inner);
    tauri::async_runtime::spawn_blocking(move || {
        let rpc_params = params.unwrap_or_else(|| serde_json::json!({}));
        let (req_gen, res) = send_rpc_inner(
            &state_arc,
            &method,
            rpc_params.clone(),
            Duration::from_secs(30),
        )?;
        // Resolving an approval/elicitation dismisses its native notification.
        if matches!(
            method.as_str(),
            "approval/respond" | "input/respond" | "elicitation/respond"
        ) {
            if let Some(request_id) = rpc_params
                .get("request_id")
                .and_then(|v| v.as_str())
                .filter(|s| !s.is_empty())
            {
                if let Some(bridge) = app.try_state::<crate::system_bridge::SystemBridge>() {
                    bridge.clear(&app, request_id);
                }
            }
        }
        if method == "workspace/set"
            || method == "config/update"
            || (method == "worktree/create"
                && res
                    .get("switched")
                    .and_then(|v| v.as_bool())
                    .unwrap_or(false))
        {
            if let Ok(mut inner) = state_arc.lock() {
                if inner.generation == req_gen {
                    if let Some(ws) = res.get("workspace_root").and_then(|v| v.as_str()) {
                        inner.cwd = ws.to_string();
                    }
                    if let Some(sb) = res.get("sandbox_mode").and_then(|v| v.as_str()) {
                        inner.sandbox_mode = sb.to_string();
                    }
                    if let Some(ap) = res.get("approval_policy").and_then(|v| v.as_str()) {
                        inner.approval_policy = ap.to_string();
                    }
                }
            }
        }
        Ok(res)
    })
    .await
    .map_err(|e| format!("Failed to join rpc task: {e}"))?
}

#[tauri::command]
pub(crate) async fn local_agent_respond(
    state: tauri::State<'_, LocalAgentState>,
    id: serde_json::Value,
    result: Option<serde_json::Value>,
    error: Option<serde_json::Value>,
) -> Result<(), String> {
    use std::io::Write;
    let state_arc = Arc::clone(&state.inner);
    tauri::async_runtime::spawn_blocking(move || {
        let mut inner = state_arc
            .lock()
            .map_err(|_| "local agent state lock poisoned".to_string())?;
        let stdin = inner
            .stdin
            .as_mut()
            .ok_or_else(|| "local agent is not running".to_string())?;
        let mut msg = serde_json::json!({
            "jsonrpc": "2.0",
            "id": id,
        });
        if let Some(err) = error {
            msg["error"] = err;
        } else {
            msg["result"] = result.unwrap_or_else(|| serde_json::json!({}));
        }
        let line = serde_json::to_string(&msg).map_err(|e| e.to_string())?;
        writeln!(stdin, "{line}")
            .and_then(|_| stdin.flush())
            .map_err(|e| format!("failed to write JSON-RPC response: {e}"))
    })
    .await
    .map_err(|e| format!("Failed to join respond task: {e}"))?
}