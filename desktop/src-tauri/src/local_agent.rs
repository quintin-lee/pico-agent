use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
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
    generation: u64,
    pending: Arc<Mutex<HashMap<u64, RpcWaiter>>>,
}

pub(crate) struct LocalAgentState {
    inner: Arc<Mutex<LocalAgentInner>>,
    lifecycle: Arc<Mutex<()>>,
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

    fn detach_for_stop(inner: &mut LocalAgentInner) -> (Option<ChildStdin>, Option<Child>) {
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

    fn terminate_detached(stdin: Option<ChildStdin>, child: Option<Child>) {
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

/// Backend binary names probed next to the desktop executable, most specific first.
/// `pico-agent-sidecar` is the copy bundled via `bundle.externalBin`
/// (see `sidecar-bundle.conf.json`); the plain names cover dev/manual installs.
const BACKEND_BINARY_NAMES: [&str; 4] = [
    "pico-agent-sidecar",
    "pico-agent-sidecar.exe",
    "pico-agent",
    "pico-agent.exe",
];

/// Finds the backend binary bundled next to the desktop executable.
///
/// Skips any candidate that resolves to the executable itself, so a packaged
/// GUI binary can never be mistaken for (and re-spawned as) the backend.
fn find_backend_next_to(exe: &Path) -> Option<PathBuf> {
    let dir = exe.parent()?;
    let exe_self = std::fs::canonicalize(exe).ok();
    for name in BACKEND_BINARY_NAMES {
        let candidate = dir.join(name);
        if !candidate.is_file() {
            continue;
        }
        let is_exe_itself = exe_self
            .as_ref()
            .is_some_and(|self_path| {
                std::fs::canonicalize(&candidate).is_ok_and(|c| c == *self_path)
            });
        if !is_exe_itself {
            return Some(candidate);
        }
    }
    None
}

fn find_backend_in_paths(path_var: &std::ffi::OsStr, exe: Option<&Path>) -> Option<PathBuf> {
    let exe_self = exe.and_then(|p| std::fs::canonicalize(p).ok());
    let bin_name = if cfg!(windows) {
        "pico-agent.exe"
    } else {
        "pico-agent"
    };
    for dir in std::env::split_paths(path_var) {
        let candidate = dir.join(bin_name);
        if !candidate.is_file() {
            continue;
        }
        let is_exe_itself = exe_self.as_ref().is_some_and(|self_path| {
            std::fs::canonicalize(&candidate).is_ok_and(|c| c == *self_path)
        });
        if !is_exe_itself {
            return Some(candidate);
        }
    }
    None
}

fn resolve_pico_agent_binary() -> Result<PathBuf, String> {
    if let Ok(env_bin) = std::env::var("PICO_AGENT_BIN") {
        let pb = PathBuf::from(env_bin.trim());
        if pb.is_file() {
            return Ok(pb);
        }
    }
    let current_exe = std::env::current_exe().ok();
    if let Some(ref exe) = current_exe {
        if let Some(found) = find_backend_next_to(exe) {
            return Ok(found);
        }
    }
    #[cfg(debug_assertions)]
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
    if let Some(path_var) = std::env::var_os("PATH") {
        if let Some(found) = find_backend_in_paths(&path_var, current_exe.as_deref()) {
            return Ok(found);
        }
    }
    Err("pico-agent executable not found; please build build/pico-agent or set PICO_AGENT_BIN".to_string())
}

fn json_rpc_id_as_u64(val: &serde_json::Value) -> Option<u64> {
    if let Some(u) = val.as_u64() {
        return Some(u);
    }
    if let Some(f) = val.as_f64() {
        if f.is_finite() && f >= 0.0 && f.fract() == 0.0 && f <= (1u64 << 53) as f64 {
            return Some(f as u64);
        }
    }
    None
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

fn send_rpc_inner(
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

fn local_agent_start_sync(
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
    state: tauri::State<'_, LocalAgentState>,
    method: String,
    params: Option<serde_json::Value>,
) -> Result<serde_json::Value, String> {
    let state_arc = Arc::clone(&state.inner);
    tauri::async_runtime::spawn_blocking(move || {
        let (req_gen, res) = send_rpc_inner(
            &state_arc,
            &method,
            params.unwrap_or_else(|| serde_json::json!({})),
            Duration::from_secs(30),
        )?;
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

#[cfg(test)]
mod tests {
    use super::{
        find_backend_in_paths, find_backend_next_to, json_rpc_id_as_u64, validate_approval_policy,
        validate_sandbox_mode,
    };
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicU32, Ordering};

    fn temp_test_dir(name: &str) -> PathBuf {
        static COUNTER: AtomicU32 = AtomicU32::new(0);
        let dir = std::env::temp_dir().join(format!(
            "pico-agent-local-agent-{}-{}-{}",
            name,
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::SeqCst)
        ));
        std::fs::create_dir_all(&dir).expect("create temp test dir");
        dir
    }

    #[test]
    fn prefers_bundled_sidecar_next_to_executable() {
        let dir = temp_test_dir("sidecar-prefer");
        let exe = dir.join("pico-agent-desktop");
        std::fs::write(&exe, b"gui").unwrap();
        std::fs::write(dir.join("pico-agent"), b"plain").unwrap();
        let sidecar = dir.join("pico-agent-sidecar");
        std::fs::write(&sidecar, b"backend").unwrap();
        assert_eq!(find_backend_next_to(&exe), Some(sidecar.clone()));
        std::fs::remove_dir_all(&dir).ok();
    }

    #[test]
    fn finds_plain_backend_name_next_to_executable() {
        let dir = temp_test_dir("plain-name");
        let exe = dir.join("pico-agent-desktop");
        std::fs::write(&exe, b"gui").unwrap();
        let plain = dir.join("pico-agent");
        std::fs::write(&plain, b"backend").unwrap();
        assert_eq!(find_backend_next_to(&exe), Some(plain));
        std::fs::remove_dir_all(&dir).ok();
    }

    #[test]
    fn never_resolves_to_the_executable_itself() {
        let dir = temp_test_dir("self-skip");
        let exe = dir.join("pico-agent");
        std::fs::write(&exe, b"gui-named-like-backend").unwrap();
        assert_eq!(find_backend_next_to(&exe), None);
        std::fs::remove_dir_all(&dir).ok();
    }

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

    #[test]
    fn parses_json_rpc_numeric_ids() {
        assert_eq!(json_rpc_id_as_u64(&serde_json::json!(1)), Some(1));
        assert_eq!(json_rpc_id_as_u64(&serde_json::json!(1.0)), Some(1));
        assert_eq!(json_rpc_id_as_u64(&serde_json::json!(0.0)), Some(0));
        assert_eq!(json_rpc_id_as_u64(&serde_json::json!(1.5)), None);
        assert_eq!(json_rpc_id_as_u64(&serde_json::json!(-1)), None);
        assert_eq!(json_rpc_id_as_u64(&serde_json::json!(-1.0)), None);
        assert_eq!(json_rpc_id_as_u64(&serde_json::json!("1")), None);
        assert_eq!(json_rpc_id_as_u64(&serde_json::Value::Null), None);
    }

    #[test]
    fn path_lookup_skips_current_executable() {
        let dir1 = temp_test_dir("path-self-1");
        let dir2 = temp_test_dir("path-self-2");
        let bin_name = if cfg!(windows) {
            "pico-agent.exe"
        } else {
            "pico-agent"
        };
        let self_exe = dir1.join(bin_name);
        let real_backend = dir2.join(bin_name);
        std::fs::write(&self_exe, b"gui").unwrap();
        std::fs::write(&real_backend, b"backend").unwrap();

        let only_self = std::env::join_paths([&dir1]).unwrap();
        assert_eq!(find_backend_in_paths(&only_self, Some(&self_exe)), None);

        let both = std::env::join_paths([&dir1, &dir2]).unwrap();
        assert_eq!(
            find_backend_in_paths(&both, Some(&self_exe)),
            Some(real_backend)
        );

        std::fs::remove_dir_all(&dir1).ok();
        std::fs::remove_dir_all(&dir2).ok();
    }
}
