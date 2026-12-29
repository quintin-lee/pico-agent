use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};
use tauri::{Emitter, Manager};

use crate::jsonrpc_route::RpcWaiter;
use crate::sidecar::resolve_pico_agent_binary;

/// Exceeds the C thread host's 5-second worker shutdown window so workers
/// can flush session files and exit cleanly before SIGKILL fallback.
pub(crate) const HOST_STOP_TIMEOUT_MS: u64 = 7_000;
const HOST_CTRL_TIMEOUT: Duration = Duration::from_secs(15);
const HOST_RPC_TIMEOUT: Duration = Duration::from_secs(30);

struct WorkspaceHostInner {
    child: Option<Child>,
    stdin: Option<ChildStdin>,
    binary_path: String,
    home: String,
    warnings: Vec<String>,
    next_id: u64,
    generation: u64,
    pending: Arc<Mutex<HashMap<u64, RpcWaiter>>>,
}

pub(crate) struct WorkspaceHostState {
    inner: Arc<Mutex<WorkspaceHostInner>>,
    lifecycle: Arc<Mutex<()>>,
}

fn drain_pending_with_error(pending: &Arc<Mutex<HashMap<u64, RpcWaiter>>>, msg: &str) {
    if let Ok(mut map) = pending.lock() {
        for (_, waiter) in map.drain() {
            if let Ok(mut slot) = waiter.0.lock() {
                *slot = Some(Err(msg.to_string()));
            }
            waiter.1.notify_all();
        }
    }
}

impl WorkspaceHostState {
    pub(crate) fn new() -> Self {
        Self {
            inner: Arc::new(Mutex::new(WorkspaceHostInner {
                child: None,
                stdin: None,
                binary_path: String::new(),
                home: String::new(),
                warnings: Vec::new(),
                next_id: 1,
                generation: 0,
                pending: Arc::new(Mutex::new(HashMap::new())),
            })),
            lifecycle: Arc::new(Mutex::new(())),
        }
    }

    fn detach_for_stop(inner: &mut WorkspaceHostInner) -> (Option<ChildStdin>, Option<Child>) {
        inner.generation = inner.generation.wrapping_add(1);
        let stdin = inner.stdin.take();
        let child = inner.child.take();
        drain_pending_with_error(&inner.pending, "workspace host stopped");
        (stdin, child)
    }

    fn terminate_detached(stdin: Option<ChildStdin>, child: Option<Child>) {
        if let Some(mut stdin) = stdin {
            let _ = writeln!(stdin, r#"{{"jsonrpc":"2.0","id":0,"method":"shutdown","params":{{}}}}"#);
            let _ = stdin.flush();
            drop(stdin);
        }
        if let Some(mut child) = child {
            crate::workspace_host_reap::terminate_child(
                &mut child,
                Duration::from_millis(HOST_STOP_TIMEOUT_MS),
            );
        }
    }

    pub(crate) fn stop_sync(&self) {
        let _life = self.lifecycle.lock().unwrap_or_else(|e| e.into_inner());
        let detached = self
            .inner
            .lock()
            .ok()
            .map(|mut inner| Self::detach_for_stop(&mut inner));
        if let Some((stdin, child)) = detached {
            Self::terminate_detached(stdin, child);
        }
    }
}

impl Drop for WorkspaceHostState {
    fn drop(&mut self) {
        self.stop_sync();
    }
}

#[derive(serde::Serialize)]
pub(crate) struct WorkspaceHostStatus {
    running: bool,
    binary_path: String,
    home: String,
    warnings: Vec<String>,
}

fn route_host_line(
    pending: &Arc<Mutex<HashMap<u64, RpcWaiter>>>,
    line: &str,
) -> Option<serde_json::Value> {
    match crate::jsonrpc_route::route_jsonrpc_line(pending, line) {
        crate::jsonrpc_route::RoutedLine::Notification(v) => Some(v),
        crate::jsonrpc_route::RoutedLine::Response | crate::jsonrpc_route::RoutedLine::Ignored => None,
    }
}

fn send_host_rpc_inner(
    state_arc: &Arc<Mutex<WorkspaceHostInner>>,
    method: &str,
    params: serde_json::Value,
    timeout: Duration,
) -> Result<(u64, serde_json::Value), String> {
    let waiter: RpcWaiter = Arc::new((Mutex::new(None), Condvar::new()));
    let (req_id, req_gen, pending_arc) = {
        let mut inner = state_arc
            .lock()
            .map_err(|_| "workspace host lock poisoned".to_string())?;
        if inner.stdin.is_none() {
            return Err("workspace host is not running".to_string());
        }
        let id = inner.next_id;
        inner.next_id = inner.next_id.wrapping_add(1).max(1);
        let req_gen = inner.generation;
        let pending_arc = Arc::clone(&inner.pending);
        pending_arc
            .lock()
            .map_err(|_| "pending table poisoned".to_string())?
            .insert(id, Arc::clone(&waiter));
        let payload = serde_json::json!({
            "jsonrpc": "2.0",
            "id": id,
            "method": method,
            "params": params,
        });
        let line = serde_json::to_string(&payload).map_err(|e| e.to_string())?;
        let stdin = inner.stdin.as_mut().expect("checked above");
        if let Err(err) = writeln!(stdin, "{line}").and_then(|_| stdin.flush()) {
            if let Ok(mut map) = pending_arc.lock() {
                map.remove(&id);
            }
            return Err(format!("failed to write to workspace host: {err}"));
        }
        (id, req_gen, pending_arc)
    };

    let (lock, cvar) = &*waiter;
    let mut slot = lock
        .lock()
        .map_err(|_| "rpc waiter lock poisoned".to_string())?;
    let deadline = Instant::now() + timeout;
    while slot.is_none() {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            if let Ok(mut map) = pending_arc.lock() {
                map.remove(&req_id);
            }
            return Err(format!("workspace host RPC '{method}' timed out"));
        }
        let (next, _) = cvar
            .wait_timeout(slot, remaining)
            .map_err(|_| "rpc waiter poisoned".to_string())?;
        slot = next;
    }
    let result = slot.take().unwrap_or_else(|| Err("empty response".to_string()));
    result.map(|v| (req_gen, v))
}

#[tauri::command]
pub(crate) async fn workspace_host_status(
    state: tauri::State<'_, WorkspaceHostState>,
) -> Result<WorkspaceHostStatus, String> {
    let mut inner = state
        .inner
        .lock()
        .map_err(|_| "workspace host lock poisoned".to_string())?;
    let running = inner
        .child
        .as_mut()
        .map(|c| matches!(c.try_wait(), Ok(None)))
        .unwrap_or(false);
    Ok(WorkspaceHostStatus {
        running,
        binary_path: inner.binary_path.clone(),
        home: inner.home.clone(),
        warnings: inner.warnings.clone(),
    })
}

#[tauri::command]
pub(crate) async fn workspace_host_start(
    app: tauri::AppHandle,
    state: tauri::State<'_, WorkspaceHostState>,
) -> Result<serde_json::Value, String> {
    let state_arc = Arc::clone(&state.inner);
    let lifecycle_arc = Arc::clone(&state.lifecycle);
    tauri::async_runtime::spawn_blocking(move || {
        let _life = lifecycle_arc
            .lock()
            .map_err(|_| "lifecycle lock poisoned".to_string())?;
        let detached = state_arc
            .lock()
            .ok()
            .map(|mut inner| WorkspaceHostState::detach_for_stop(&mut inner));
        if let Some((stdin, child)) = detached {
            WorkspaceHostState::terminate_detached(stdin, child);
        }

        let bin = resolve_pico_agent_binary()?;
        let mut cmd = Command::new(&bin);
        cmd.args(["app-server", "--thread-host", "--stdio"])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null());
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            cmd.creation_flags(CREATE_NO_WINDOW);
        }
        let mut child = cmd
            .spawn()
            .map_err(|e| format!("failed to spawn thread host ({}): {e}", bin.display()))?;
        let stdin = child
            .stdin
            .take()
            .ok_or_else(|| "failed to capture thread host stdin".to_string())?;
        let stdout = child
            .stdout
            .take()
            .ok_or_else(|| "failed to capture thread host stdout".to_string())?;

        let spawned_gen = {
            let mut inner = state_arc
                .lock()
                .map_err(|_| "workspace host lock poisoned".to_string())?;
            let child_pending = Arc::new(Mutex::new(HashMap::new()));
            let child_gen = inner.generation;
            let reader_state = Arc::clone(&state_arc);
            let pending_clone = Arc::clone(&child_pending);
            let app_clone = app.clone();

            std::thread::spawn(move || {
                // Bounded-line reading shared with the local agent channel: a
                // single line beyond HOST_MAX_LINE_BYTES aborts the reader
                // instead of buffering an unbounded notification payload.
                let mut reader = BufReader::new(stdout);
                let mut buf = Vec::new();
                loop {
                    buf.clear();
                    match (&mut reader)
                        .take((crate::local_agent::HOST_MAX_LINE_BYTES + 1) as u64)
                        .read_until(b'\n', &mut buf)
                    {
                        Ok(0) => break,
                        Ok(_) => {
                            if buf.len() > crate::local_agent::HOST_MAX_LINE_BYTES {
                                break;
                            }
                            while matches!(buf.last(), Some(b'\n' | b'\r')) {
                                buf.pop();
                            }
                            let line = String::from_utf8_lossy(&buf);
                            if let Some(notif) = route_host_line(&pending_clone, &line) {
                                if let Some(bridge) =
                                    app_clone.try_state::<crate::system_bridge::SystemBridge>()
                                {
                                    bridge.handle(&app_clone, "workspace_host", &notif);
                                }
                                let _ = app_clone.emit("workspace-host-event", notif);
                            }
                        }
                        Err(_) => break,
                    }
                }
                let mut is_current = false;
                let mut child_to_reap: Option<Child> = None;
                if let Ok(mut inner) = reader_state.lock() {
                    if inner.generation == child_gen && inner.child.is_some() {
                        is_current = true;
                        inner.stdin = None;
                        child_to_reap = inner.child.take();
                    }
                }
                if let Some(mut c) = child_to_reap {
                    crate::workspace_host_reap::terminate_child(&mut c, Duration::from_secs(2));
                }
                drain_pending_with_error(&pending_clone, "workspace host exited");
                if is_current {
                    let exited = serde_json::json!({ "method": "host/exited", "params": {} });
                    if let Some(bridge) =
                        app_clone.try_state::<crate::system_bridge::SystemBridge>()
                    {
                        bridge.handle(&app_clone, "workspace_host", &exited);
                    }
                    let _ = app_clone.emit("workspace-host-event", exited);
                }
            });

            inner.pending = child_pending;
            inner.binary_path = bin.to_string_lossy().into_owned();
            inner.stdin = Some(stdin);
            inner.child = Some(child);
            child_gen
        };

        let init_res = send_host_rpc_inner(
            &state_arc,
            "initialize",
            serde_json::json!({}),
            HOST_CTRL_TIMEOUT,
        );
        let info_res = if init_res.is_ok() {
            send_host_rpc_inner(
                &state_arc,
                "workspace/hostInfo",
                serde_json::json!({}),
                HOST_CTRL_TIMEOUT,
            )
        } else {
            Err(init_res.unwrap_err())
        };

        match info_res {
            Ok((_, info)) => {
                if let Ok(mut inner) = state_arc.lock() {
                    if inner.generation == spawned_gen {
                        if let Some(h) = info.get("home").and_then(|v| v.as_str()) {
                            inner.home = h.to_string();
                        }
                        inner.warnings = info
                            .get("catalogWarnings")
                            .and_then(|v| v.as_array())
                            .map(|arr| {
                                arr.iter()
                                    .filter_map(|x| x.as_str().map(str::to_string))
                                    .collect()
                            })
                            .unwrap_or_default();
                    }
                }
                Ok(info)
            }
            Err(err) => {
                let detached = state_arc.lock().ok().and_then(|mut inner| {
                    if inner.generation == spawned_gen {
                        Some(WorkspaceHostState::detach_for_stop(&mut inner))
                    } else {
                        None
                    }
                });
                if let Some((stdin, child)) = detached {
                    WorkspaceHostState::terminate_detached(stdin, child);
                }
                Err(err)
            }
        }
    })
    .await
    .map_err(|e| format!("failed to join host start task: {e}"))?
}

#[tauri::command]
pub(crate) async fn workspace_host_stop(
    state: tauri::State<'_, WorkspaceHostState>,
) -> Result<(), String> {
    let state_arc = Arc::clone(&state.inner);
    let lifecycle_arc = Arc::clone(&state.lifecycle);
    tauri::async_runtime::spawn_blocking(move || {
        let _life = lifecycle_arc
            .lock()
            .map_err(|_| "lifecycle lock poisoned".to_string())?;
        let detached = {
            let mut inner = state_arc
                .lock()
                .map_err(|_| "workspace host lock poisoned".to_string())?;
            WorkspaceHostState::detach_for_stop(&mut inner)
        };
        WorkspaceHostState::terminate_detached(detached.0, detached.1);
        Ok(())
    })
    .await
    .map_err(|e| format!("failed to join host stop task: {e}"))?
}

#[tauri::command]
pub(crate) async fn workspace_host_rpc(
    app: tauri::AppHandle,
    state: tauri::State<'_, WorkspaceHostState>,
    method: String,
    params: Option<serde_json::Value>,
) -> Result<serde_json::Value, String> {
    let state_arc = Arc::clone(&state.inner);
    tauri::async_runtime::spawn_blocking(move || {
        let rpc_params = params.unwrap_or_else(|| serde_json::json!({}));
        let (_, res) = send_host_rpc_inner(&state_arc, &method, rpc_params.clone(), HOST_RPC_TIMEOUT)?;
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
        Ok(res)
    })
    .await
    .map_err(|e| format!("failed to join host rpc task: {e}"))?
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shutdown_wait_exceeds_host_worker_timeout() {
        assert!(HOST_STOP_TIMEOUT_MS > 5_000);
        assert_eq!(HOST_STOP_TIMEOUT_MS, 7_000);
    }

    #[test]
    fn routes_response_to_pending_waiter() {
        let pending = Arc::new(Mutex::new(HashMap::new()));
        let waiter: RpcWaiter = Arc::new((Mutex::new(None), Condvar::new()));
        pending.lock().unwrap().insert(42, Arc::clone(&waiter));

        let notif = route_host_line(
            &pending,
            r#"{"jsonrpc":"2.0","id":42,"result":{"ok":true}}"#,
        );
        assert!(notif.is_none());
        let got = waiter.0.lock().unwrap().take().unwrap().unwrap();
        assert_eq!(got, serde_json::json!({ "ok": true }));
    }

    #[test]
    fn forwards_notification_lines() {
        let pending = Arc::new(Mutex::new(HashMap::new()));
        let notif = route_host_line(
            &pending,
            r#"{"jsonrpc":"2.0","method":"thread/updated","params":{"threadId":"t1"}}"#,
        );
        assert_eq!(
            notif.unwrap().get("method").and_then(|v| v.as_str()),
            Some("thread/updated")
        );
    }

    #[test]
    fn detach_rejects_all_pending_rpcs() {
        let state = WorkspaceHostState::new();
        let waiter: RpcWaiter = Arc::new((Mutex::new(None), Condvar::new()));
        {
            let inner = state.inner.lock().unwrap();
            inner.pending.lock().unwrap().insert(7, Arc::clone(&waiter));
        }
        state.stop_sync();
        let outcome = waiter.0.lock().unwrap().take().unwrap();
        assert!(outcome.is_err());
    }
}
