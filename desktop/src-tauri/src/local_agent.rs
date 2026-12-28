use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};
use tauri::Emitter;

use crate::sidecar::{
    json_rpc_id_as_u64, resolve_pico_agent_binary, validate_approval_policy, validate_sandbox_mode,
};
use crate::workspace::validate_workspace_dir_inner;

pub(crate) type RpcWaiter = Arc<(Mutex<Option<Result<serde_json::Value, String>>>, Condvar)>;

pub(crate) struct LocalAgentInner {
    pub(crate) child: Option<Child>,
    pub(crate) stdin: Option<ChildStdin>,
    pub(crate) binary_path: String,
    pub(crate) cwd: String,
    pub(crate) sandbox_mode: String,
    pub(crate) approval_policy: String,
    pub(crate) next_id: u64,
    pub(crate) generation: u64,
    pub(crate) pending: Arc<Mutex<HashMap<u64, RpcWaiter>>>,
}

pub(crate) struct LocalAgentState {
    pub(crate) inner: Arc<Mutex<LocalAgentInner>>,
    pub(crate) lifecycle: Arc<Mutex<()>>,
}

impl LocalAgentState {
    pub(crate) fn new() -> Self {
        Self {
            inner: Arc::new(Mutex::new(LocalAgentInner {
                child: None,
                stdin: None,
                binary_path: String::new(),
                cwd: String::new(),
                sandbox_mode: "workspace-write".to_string(),
                approval_policy: "on-request".to_string(),
                next_id: 1,
                generation: 0,
                pending: Arc::new(Mutex::new(HashMap::new())),
            })),
            lifecycle: Arc::new(Mutex::new(())),
        }
    }

    pub(crate) fn detach_for_stop(inner: &mut LocalAgentInner) -> (Option<ChildStdin>, Option<Child>) {
        inner.generation = inner.generation.wrapping_add(1);
        let stdin = inner.stdin.take();
        let child = inner.child.take();
        if let Ok(mut pending) = inner.pending.lock() {
            for (_, waiter) in pending.drain() {
                if let Ok(mut slot) = waiter.0.lock() {
                    *slot = Some(Err("local agent stopped".to_string()));
                }
                waiter.1.notify_all();
            }
        }
        (stdin, child)
    }

    pub(crate) fn terminate_detached(stdin: Option<ChildStdin>, child: Option<Child>) {
        if let Some(mut stdin) = stdin {
            let _ = writeln!(stdin, r#"{{"jsonrpc":"2.0","id":0,"method":"shutdown"}}"#);
            let _ = stdin.flush();
            drop(stdin);
        }
        if let Some(mut child) = child {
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

impl Drop for LocalAgentState {
    fn drop(&mut self) {
        self.stop_sync();
    }
}

#[derive(serde::Serialize)]
pub(crate) struct LocalAgentStatus {
    pub(crate) running: bool,
    pub(crate) binary_path: String,
    pub(crate) cwd: String,
    pub(crate) sandbox_mode: String,
    pub(crate) approval_policy: String,
}

pub(crate) fn handle_app_server_line(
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
    if let Some(id_num) = val.get("id").and_then(json_rpc_id_as_u64) {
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

pub(crate) fn send_rpc_inner(
    state_arc: &Arc<Mutex<LocalAgentInner>>,
    method: &str,
    params: serde_json::Value,
    timeout: Duration,
) -> Result<(u64, serde_json::Value), String> {
    let (id, req_gen, waiter, pending_arc) = {
        let mut inner = state_arc.lock().map_err(|_| "state lock poisoned".to_string())?;
        if inner.stdin.is_none() {
            return Err("Local coding engine has not started yet".to_string());
        }
        let id = inner.next_id;
        inner.next_id += 1;
        let req_gen = inner.generation;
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
        (id, req_gen, waiter, inner.pending.clone())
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
    let val = slot.take().unwrap_or_else(|| Err("empty rpc response".to_string()))?;
    Ok((req_gen, val))
}

pub(crate) fn local_agent_start_sync(
    app: tauri::AppHandle,
    state_arc: Arc<Mutex<LocalAgentInner>>,
    lifecycle_arc: Arc<Mutex<()>>,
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

    let _life = lifecycle_arc.lock().map_err(|_| "lifecycle lock poisoned".to_string())?;
    let (to_stop, reused_init) = {
        let mut inner = state_arc.lock().map_err(|_| "state lock poisoned".to_string())?;
        if inner.child.is_some() {
            let needs_restart = inner.cwd != valid_cwd
                || inner.sandbox_mode != sandbox_mode
                || inner.approval_policy != approval_policy;
            if !needs_restart {
                (None, true)
            } else {
                (Some(LocalAgentState::detach_for_stop(&mut inner)), false)
            }
        } else {
            (None, false)
        }
    };
    if reused_init {
        return send_rpc_inner(
            &state_arc,
            "initialize",
            serde_json::json!({}),
            Duration::from_secs(10),
        )
        .map(|(_, val)| val);
    }
    if let Some((old_stdin, old_child)) = to_stop {
        LocalAgentState::terminate_detached(old_stdin, old_child);
    }

    let spawned_gen = {
        let bin = resolve_pico_agent_binary()?;
        let mut cmd = Command::new(&bin);
        cmd.args([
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
        .stderr(Stdio::inherit());
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            cmd.creation_flags(CREATE_NO_WINDOW);
        }
        let mut child = cmd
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

        let mut inner = state_arc.lock().map_err(|_| "state lock poisoned".to_string())?;
        inner.generation = inner.generation.wrapping_add(1);
        let child_gen = inner.generation;
        let child_pending: Arc<Mutex<HashMap<u64, RpcWaiter>>> =
            Arc::new(Mutex::new(HashMap::new()));
        let pending_clone = Arc::clone(&child_pending);
        let reader_state = Arc::clone(&state_arc);
        let app_clone = app.clone();
        std::thread::spawn(move || {
            let mut reader = BufReader::new(stdout);
            let mut buf = Vec::new();
            const MAX_LINE_BYTES: usize = 32 * 1024 * 1024;
            loop {
                buf.clear();
                match (&mut reader)
                    .take((MAX_LINE_BYTES + 1) as u64)
                    .read_until(b'\n', &mut buf)
                {
                    Ok(0) => break,
                    Ok(_) => {
                        if buf.len() > MAX_LINE_BYTES {
                            break;
                        }
                        while matches!(buf.last(), Some(b'\n' | b'\r')) {
                            buf.pop();
                        }
                        let text = String::from_utf8_lossy(&buf);
                        handle_app_server_line(&app_clone, &pending_clone, &text);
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
                let deadline = Instant::now() + Duration::from_secs(2);
                let mut exited = false;
                while Instant::now() < deadline {
                    match c.try_wait() {
                        Ok(Some(_)) => {
                            exited = true;
                            break;
                        }
                        Ok(None) => std::thread::sleep(Duration::from_millis(25)),
                        Err(_) => break,
                    }
                }
                if !exited {
                    let _ = c.kill();
                    let _ = c.wait();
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
        child_gen
    };

    let (_, init_res) = match send_rpc_inner(
        &state_arc,
        "initialize",
        serde_json::json!({}),
        Duration::from_secs(10),
    ) {
        Ok(res) => res,
        Err(err) => {
            let detached = state_arc.lock().ok().and_then(|mut inner| {
                if inner.generation == spawned_gen {
                    Some(LocalAgentState::detach_for_stop(&mut inner))
                } else {
                    None
                }
            });
            if let Some((stdin, child)) = detached {
                LocalAgentState::terminate_detached(stdin, child);
            }
            return Err(err);
        }
    };
    if let Ok(mut inner) = state_arc.lock() {
        if inner.generation == spawned_gen {
            if let Some(sb) = init_res.get("sandbox_mode").and_then(|v| v.as_str()) {
                inner.sandbox_mode = sb.to_string();
            }
            if let Some(ap) = init_res.get("approval_policy").and_then(|v| v.as_str()) {
                inner.approval_policy = ap.to_string();
            }
        }
    }
    Ok(init_res)
}