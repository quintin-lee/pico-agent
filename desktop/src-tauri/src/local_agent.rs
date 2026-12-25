use std::collections::HashMap;
use std::io::{BufRead, BufReader, Write};
use std::path::PathBuf;
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};
use tauri::Emitter;

use crate::workspace::validate_workspace_dir_inner;

type RpcWaiter = Arc<(Mutex<Option<Result<serde_json::Value, String>>>, Condvar)>;

struct LocalAgentInner {
    child: Option<Child>,
    stdin: Option<ChildStdin>,
    binary_path: String,
    cwd: String,
    sandbox_mode: String,
    approval_policy: String,
    next_id: u64,
    pending: Arc<Mutex<HashMap<u64, RpcWaiter>>>,
}

pub(crate) struct LocalAgentState(Arc<Mutex<LocalAgentInner>>);

impl LocalAgentState {
    pub(crate) fn new() -> Self {
        Self(Arc::new(Mutex::new(LocalAgentInner {
            child: None,
            stdin: None,
            binary_path: String::new(),
            cwd: String::new(),
            sandbox_mode: "workspace-write".to_string(),
            approval_policy: "on-request".to_string(),
            next_id: 1,
            pending: Arc::new(Mutex::new(HashMap::new())),
        })))
    }

    fn stop_locked(inner: &mut LocalAgentInner) {
        if let Some(mut stdin) = inner.stdin.take() {
            let _ = writeln!(stdin, r#"{{"jsonrpc":"2.0","id":0,"method":"shutdown"}}"#);
            let _ = stdin.flush();
            drop(stdin);
        }
        if let Some(mut child) = inner.child.take() {
            let mut exited = false;
            for _ in 0..30 {
                match child.try_wait() {
                    Ok(Some(_)) => {
                        exited = true;
                        break;
                    }
                    Ok(None) => std::thread::sleep(Duration::from_millis(50)),
                    Err(_) => break,
                }
            }
            if !exited {
                let _ = child.kill();
                let _ = child.wait();
            }
        }
        if let Ok(mut pending) = inner.pending.lock() {
            for (_, waiter) in pending.drain() {
                if let Ok(mut slot) = waiter.0.lock() {
                    *slot = Some(Err("local agent stopped".to_string()));
                }
                waiter.1.notify_all();
            }
        }
    }
}

impl Drop for LocalAgentState {
    fn drop(&mut self) {
        if let Ok(mut inner) = self.0.lock() {
            Self::stop_locked(&mut inner);
        }
    }
}

#[derive(serde::Serialize)]
pub(crate) struct LocalAgentStatus {
    running: bool,
    binary_path: String,
    cwd: String,
    sandbox_mode: String,
    approval_policy: String,
}

fn validate_sandbox_mode(s: &str) -> Result<&str, String> {
    match s {
        "read-only" | "workspace-write" | "danger-full-access" => Ok(s),
        _ => Err(format!("Invalid sandbox mode: {s}")),
    }
}

fn validate_approval_policy(s: &str) -> Result<&str, String> {
    match s {
        "untrusted" | "on-failure" | "on-request" | "never" => Ok(s),
        _ => Err(format!("Invalid approval policy: {s}")),
    }
}

fn resolve_pico_agent_binary() -> Result<PathBuf, String> {
    if let Ok(env_bin) = std::env::var("PICO_AGENT_BIN") {
        let pb = PathBuf::from(env_bin.trim());
        if pb.is_file() {
            return Ok(pb);
        }
    }
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            for name in ["pico-agent", "pico-agent-sidecar", "pico-agent.exe"] {
                let candidate = dir.join(name);
                if candidate.is_file() {
                    return Ok(candidate);
                }
            }
        }
    }
    for rel in [
        "build/pico-agent",
        "../build/pico-agent",
        "../../build/pico-agent",
        "../../../build/pico-agent",
    ] {
        let pb = PathBuf::from(rel);
        if pb.is_file() {
            return std::fs::canonicalize(pb).or(Ok(PathBuf::from(rel)));
        }
    }
    if let Ok(path_var) = std::env::var("PATH") {
        for dir in std::env::split_paths(&path_var) {
            let candidate = dir.join("pico-agent");
            if candidate.is_file() {
                return Ok(candidate);
            }
        }
    }
    Err("pico-agent executable not found; please build build/pico-agent or set PICO_AGENT_BIN".to_string())
}

fn handle_app_server_line(
    app: &tauri::AppHandle,
    pending: &Arc<Mutex<HashMap<u64, RpcWaiter>>>,
    line: &str,
) {
    let trimmed = line.trim();
    if trimmed.is_empty() {
        return;
    }
    let Ok(val) = serde_json::from_str::<serde_json::Value>(trimmed) else {
        return;
    };
    if let Some(id_num) = val.get("id").and_then(|v| v.as_u64()) {
        if val.get("result").is_some() || val.get("error").is_some() {
            let waiter = pending.lock().ok().and_then(|mut map| map.remove(&id_num));
            if let Some(w) = waiter {
                let outcome = if let Some(err) = val.get("error") {
                    let msg = err
                        .get("message")
                        .and_then(|m| m.as_str())
                        .unwrap_or("JSON-RPC error")
                        .to_string();
                    Err(msg)
                } else {
                    Ok(val.get("result").cloned().unwrap_or(serde_json::Value::Null))
                };
                if let Ok(mut slot) = w.0.lock() {
                    *slot = Some(outcome);
                }
                w.1.notify_all();
            }
            return;
        }
    }
    if val.get("method").is_some() {
        let _ = app.emit("local-agent-event", val);
    }
}

fn send_rpc_inner(
    state_arc: &Arc<Mutex<LocalAgentInner>>,
    method: &str,
    params: serde_json::Value,
    timeout: Duration,
) -> Result<serde_json::Value, String> {
    let (id, waiter, pending_arc) = {
        let mut inner = state_arc.lock().map_err(|_| "state lock poisoned".to_string())?;
        if inner.stdin.is_none() {
            return Err("Local coding engine has not started yet".to_string());
        }
        let id = inner.next_id;
        inner.next_id += 1;
        let waiter: RpcWaiter = Arc::new((Mutex::new(None), Condvar::new()));
        if let Ok(mut map) = inner.pending.lock() {
            map.insert(id, waiter.clone());
        }
        let req = serde_json::json!({
            "jsonrpc": "2.0",
            "id": id,
            "method": method,
            "params": params,
        });
        let line = serde_json::to_string(&req).map_err(|e| e.to_string())?;
        let stdin = inner.stdin.as_mut().unwrap();
        if let Err(e) = writeln!(stdin, "{line}").and_then(|_| stdin.flush()) {
            if let Ok(mut map) = inner.pending.lock() {
                map.remove(&id);
            }
            return Err(format!("Failed to write to app-server: {e}"));
        }
        (id, waiter, inner.pending.clone())
    };

    let deadline = Instant::now() + timeout;
    let mut slot = waiter.0.lock().map_err(|_| "rpc lock poisoned".to_string())?;
    while slot.is_none() {
        let now = Instant::now();
        if now >= deadline {
            drop(slot);
            if let Ok(mut map) = pending_arc.lock() {
                map.remove(&id);
            }
            return Err(format!("Call to {method} timed out"));
        }
        let wait_for = deadline.duration_since(now);
        let (guard, _) = waiter
            .1
            .wait_timeout(slot, wait_for)
            .map_err(|_| "rpc wait failed".to_string())?;
        slot = guard;
    }
    slot.take().unwrap_or_else(|| Err("empty rpc response".to_string()))
}

#[tauri::command]
pub(crate) fn local_agent_status(state: tauri::State<'_, LocalAgentState>) -> LocalAgentStatus {
    let Ok(inner) = state.0.lock() else {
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
    let state_arc = Arc::clone(&state.0);
    tauri::async_runtime::spawn_blocking(move || {
        local_agent_start_sync(app, state_arc, cwd, sandbox, approval)
    })
    .await
    .map_err(|e| format!("Failed to join start task: {e}"))?
}

fn local_agent_start_sync(
    app: tauri::AppHandle,
    state_arc: Arc<Mutex<LocalAgentInner>>,
    cwd: Option<String>,
    sandbox: Option<String>,
    approval: Option<String>,
) -> Result<serde_json::Value, String> {
    let raw_cwd = cwd.filter(|s| !s.trim().is_empty()).unwrap_or_else(|| {
        std::env::current_dir()
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_else(|_| ".".to_string())
    });
    let valid_cwd = validate_workspace_dir_inner(&raw_cwd)?;
    let sandbox_mode = sandbox
        .filter(|s| !s.trim().is_empty())
        .unwrap_or_else(|| "workspace-write".to_string());
    validate_sandbox_mode(&sandbox_mode)?;
    let approval_policy = approval
        .filter(|s| !s.trim().is_empty())
        .unwrap_or_else(|| "on-request".to_string());
    validate_approval_policy(&approval_policy)?;

    {
        let mut inner = state_arc.lock().map_err(|_| "state lock poisoned".to_string())?;
        if inner.child.is_some() {
            let needs_restart = inner.cwd != valid_cwd
                || inner.sandbox_mode != sandbox_mode
                || inner.approval_policy != approval_policy;
            if !needs_restart {
                drop(inner);
                return send_rpc_inner(
                    &state_arc,
                    "initialize",
                    serde_json::json!({}),
                    Duration::from_secs(10),
                );
            }
            LocalAgentState::stop_locked(&mut inner);
        }

        let bin = resolve_pico_agent_binary()?;
        let mut child = Command::new(&bin)
            .args([
                "app-server",
                "--cwd",
                &valid_cwd,
                "--sandbox",
                &sandbox_mode,
                "--approval",
                &approval_policy,
            ])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::inherit())
            .spawn()
            .map_err(|e| format!("Failed to start pico-agent app-server ({}): {e}", bin.display()))?;

        let stdin = child
            .stdin
            .take()
            .ok_or_else(|| "Failed to open app-server stdin".to_string())?;
        let stdout = child
            .stdout
            .take()
            .ok_or_else(|| "Failed to open app-server stdout".to_string())?;

        let child_pid = child.id();
        let child_pending: Arc<Mutex<HashMap<u64, RpcWaiter>>> =
            Arc::new(Mutex::new(HashMap::new()));
        let pending_clone = Arc::clone(&child_pending);
        let reader_state = Arc::clone(&state_arc);
        let app_clone = app.clone();
        std::thread::spawn(move || {
            let reader = BufReader::new(stdout);
            for line in reader.lines() {
                let Ok(text) = line else {
                    break;
                };
                handle_app_server_line(&app_clone, &pending_clone, &text);
            }
            let mut is_current = false;
            if let Ok(mut inner) = reader_state.lock() {
                if inner.child.as_ref().map(|c| c.id()) == Some(child_pid) {
                    is_current = true;
                    inner.stdin = None;
                    if let Some(mut c) = inner.child.take() {
                        let _ = c.wait();
                    }
                }
            }
            if let Ok(mut map) = pending_clone.lock() {
                for (_, w) in map.drain() {
                    if let Ok(mut slot) = w.0.lock() {
                        *slot = Some(Err("app-server has exited".to_string()));
                    }
                    w.1.notify_all();
                }
            }
            if is_current {
                let _ = app_clone.emit(
                    "local-agent-event",
                    serde_json::json!({ "method": "agent/exited", "params": {} }),
                );
            }
        });

        inner.pending = child_pending;
        inner.binary_path = bin.to_string_lossy().into_owned();
        inner.cwd = valid_cwd;
        inner.sandbox_mode = sandbox_mode;
        inner.approval_policy = approval_policy;
        inner.stdin = Some(stdin);
        inner.child = Some(child);
    }

    send_rpc_inner(
        &state_arc,
        "initialize",
        serde_json::json!({}),
        Duration::from_secs(10),
    )
}

#[tauri::command]
pub(crate) fn local_agent_stop(state: tauri::State<'_, LocalAgentState>) -> Result<(), String> {
    let mut inner = state.0.lock().map_err(|_| "state lock poisoned".to_string())?;
    LocalAgentState::stop_locked(&mut inner);
    Ok(())
}

#[tauri::command]
pub(crate) async fn local_agent_rpc(
    state: tauri::State<'_, LocalAgentState>,
    method: String,
    params: Option<serde_json::Value>,
) -> Result<serde_json::Value, String> {
    let state_arc = Arc::clone(&state.0);
    tauri::async_runtime::spawn_blocking(move || {
        let res = send_rpc_inner(
            &state_arc,
            &method,
            params.unwrap_or_else(|| serde_json::json!({})),
            Duration::from_secs(30),
        )?;
        if method == "workspace/set"
            || (method == "worktree/create"
                && res
                    .get("switched")
                    .and_then(|v| v.as_bool())
                    .unwrap_or(false))
        {
            if let Ok(mut inner) = state_arc.lock() {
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
        Ok(res)
    })
    .await
    .map_err(|e| format!("Failed to join rpc task: {e}"))?
}

#[tauri::command]
pub(crate) fn local_agent_respond(
    state: tauri::State<'_, LocalAgentState>,
    id: serde_json::Value,
    result: Option<serde_json::Value>,
    error: Option<serde_json::Value>,
) -> Result<(), String> {
    let mut inner = state
        .0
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
}

#[cfg(test)]
mod tests {
    use super::{validate_approval_policy, validate_sandbox_mode};

    #[test]
    fn validates_allowed_sandbox_modes() {
        assert_eq!(validate_sandbox_mode("read-only"), Ok("read-only"));
        assert_eq!(
            validate_sandbox_mode("workspace-write"),
            Ok("workspace-write")
        );
        assert_eq!(
            validate_sandbox_mode("danger-full-access"),
            Ok("danger-full-access")
        );
        assert!(validate_sandbox_mode("").is_err());
        assert!(validate_sandbox_mode("none").is_err());
        assert!(validate_sandbox_mode("read-only --danger").is_err());
    }

    #[test]
    fn validates_allowed_approval_policies() {
        assert_eq!(validate_approval_policy("untrusted"), Ok("untrusted"));
        assert_eq!(validate_approval_policy("on-failure"), Ok("on-failure"));
        assert_eq!(validate_approval_policy("on-request"), Ok("on-request"));
        assert_eq!(validate_approval_policy("never"), Ok("never"));
        assert!(validate_approval_policy("").is_err());
        assert!(validate_approval_policy("auto").is_err());
        assert!(validate_approval_policy("never;rm -rf /").is_err());
    }
}
