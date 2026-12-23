use std::collections::HashMap;
use std::io::{BufRead, BufReader, Write};
use std::path::PathBuf;
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};
use tauri::{Emitter, Manager};
use tauri_plugin_deep_link::DeepLinkExt;

const KEYRING_SERVICE: &str = "pico-agent";
const KEYRING_USER: &str = "auth";

struct PendingTicket(Mutex<Option<String>>);
struct StorageBackend(Mutex<&'static str>);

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

struct LocalAgentState(Mutex<LocalAgentInner>);

impl LocalAgentState {
    fn new() -> Self {
        Self(Mutex::new(LocalAgentInner {
            child: None,
            stdin: None,
            binary_path: String::new(),
            cwd: String::new(),
            sandbox_mode: "workspace-write".to_string(),
            approval_policy: "on-request".to_string(),
            next_id: 1,
            pending: Arc::new(Mutex::new(HashMap::new())),
        }))
    }

    fn stop_locked(inner: &mut LocalAgentInner) {
        if let Some(mut stdin) = inner.stdin.take() {
            let _ = writeln!(stdin, r#"{{"jsonrpc":"2.0","id":0,"method":"shutdown"}}"#);
            let _ = stdin.flush();
        }
        if let Some(mut child) = inner.child.take() {
            let _ = child.kill();
            let _ = child.wait();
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
struct LocalAgentStatus {
    running: bool,
    binary_path: String,
    cwd: String,
    sandbox_mode: String,
    approval_policy: String,
}

fn validate_workspace_dir_inner(path: &str) -> Result<String, String> {
    let trimmed = path.trim();
    if trimmed.is_empty() {
        return Err("Workspace path must not be empty".to_string());
    }
    let pb = PathBuf::from(trimmed);
    let canon = std::fs::canonicalize(&pb).map_err(|e| format!("Failed to resolve workspace path: {e}"))?;
    if !canon.is_dir() {
        return Err("The specified path is not a directory".to_string());
    }
    Ok(canon.to_string_lossy().into_owned())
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
    state: &LocalAgentState,
    method: &str,
    params: serde_json::Value,
    timeout: Duration,
) -> Result<serde_json::Value, String> {
    let (id, waiter, pending_arc) = {
        let mut inner = state.0.lock().map_err(|_| "state lock poisoned".to_string())?;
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
fn validate_workspace_dir(path: String) -> Result<String, String> {
    validate_workspace_dir_inner(&path)
}

#[tauri::command]
fn pick_workspace_dir() -> Result<Option<String>, String> {
    #[cfg(target_os = "linux")]
    {
        if let Ok(out) = Command::new("zenity")
            .args(["--file-selection", "--directory", "--title=Select workspace directory"])
            .output()
        {
            if out.status.success() {
                let s = String::from_utf8_lossy(&out.stdout).trim().to_string();
                if !s.is_empty() {
                    return Ok(Some(s));
                }
            }
            return Ok(None);
        }
        if let Ok(out) = Command::new("kdialog")
            .args(["--getexistingdirectory", "."])
            .output()
        {
            if out.status.success() {
                let s = String::from_utf8_lossy(&out.stdout).trim().to_string();
                if !s.is_empty() {
                    return Ok(Some(s));
                }
            }
            return Ok(None);
        }
        Ok(None)
    }
    #[cfg(target_os = "macos")]
    {
        let out = Command::new("osascript")
            .args(["-e", "POSIX path of (choose folder with prompt \"Select workspace directory\")"])
            .output()
            .map_err(|e| e.to_string())?;
        if out.status.success() {
            let s = String::from_utf8_lossy(&out.stdout).trim().to_string();
            if !s.is_empty() {
                return Ok(Some(s));
            }
        }
        Ok(None)
    }
    #[cfg(not(any(target_os = "linux", target_os = "macos")))]
    {
        Ok(None)
    }
}

#[tauri::command]
fn local_agent_status(state: tauri::State<'_, LocalAgentState>) -> LocalAgentStatus {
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
fn local_agent_start(
    app: tauri::AppHandle,
    state: tauri::State<'_, LocalAgentState>,
    cwd: Option<String>,
    sandbox: Option<String>,
    approval: Option<String>,
) -> Result<serde_json::Value, String> {
    let raw_cwd = cwd
        .filter(|s| !s.trim().is_empty())
        .unwrap_or_else(|| {
            std::env::current_dir()
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_else(|_| ".".to_string())
        });
    let valid_cwd = validate_workspace_dir_inner(&raw_cwd)?;
    let sandbox_mode = sandbox
        .filter(|s| !s.trim().is_empty())
        .unwrap_or_else(|| "workspace-write".to_string());
    let approval_policy = approval
        .filter(|s| !s.trim().is_empty())
        .unwrap_or_else(|| "on-request".to_string());

    {
        let mut inner = state.0.lock().map_err(|_| "state lock poisoned".to_string())?;
        if inner.child.is_some() {
            let needs_restart = inner.cwd != valid_cwd
                || inner.sandbox_mode != sandbox_mode
                || inner.approval_policy != approval_policy;
            if !needs_restart {
                drop(inner);
                return send_rpc_inner(
                    &state,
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

        let pending_clone = inner.pending.clone();
        let app_clone = app.clone();
        std::thread::spawn(move || {
            let reader = BufReader::new(stdout);
            for line in reader.lines() {
                let Ok(text) = line else {
                    break;
                };
                handle_app_server_line(&app_clone, &pending_clone, &text);
            }
            if let Ok(mut map) = pending_clone.lock() {
                for (_, w) in map.drain() {
                    if let Ok(mut slot) = w.0.lock() {
                        *slot = Some(Err("app-server has exited".to_string()));
                    }
                    w.1.notify_all();
                }
            }
            let _ = app_clone.emit(
                "local-agent-event",
                serde_json::json!({ "method": "agent/exited", "params": {} }),
            );
        });

        inner.binary_path = bin.to_string_lossy().into_owned();
        inner.cwd = valid_cwd;
        inner.sandbox_mode = sandbox_mode;
        inner.approval_policy = approval_policy;
        inner.stdin = Some(stdin);
        inner.child = Some(child);
    }

    send_rpc_inner(
        &state,
        "initialize",
        serde_json::json!({}),
        Duration::from_secs(10),
    )
}

#[tauri::command]
fn local_agent_stop(state: tauri::State<'_, LocalAgentState>) -> Result<(), String> {
    let mut inner = state.0.lock().map_err(|_| "state lock poisoned".to_string())?;
    LocalAgentState::stop_locked(&mut inner);
    Ok(())
}

#[tauri::command]
fn local_agent_rpc(
    state: tauri::State<'_, LocalAgentState>,
    method: String,
    params: Option<serde_json::Value>,
) -> Result<serde_json::Value, String> {
    let res = send_rpc_inner(
        &state,
        &method,
        params.unwrap_or_else(|| serde_json::json!({})),
        Duration::from_secs(30),
    )?;
    if (method == "workspace/set"
        || (method == "worktree/create" && res.get("switched").and_then(|v| v.as_bool()).unwrap_or(false)))
    {
        if let Ok(mut inner) = state.0.lock() {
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
}

#[derive(serde::Serialize)]
struct DesktopInfo {
    os: &'static str,
    arch: &'static str,
    version: &'static str,
    storage: &'static str,
}

fn entry() -> Result<keyring::Entry, String> {
    keyring::Entry::new(KEYRING_SERVICE, KEYRING_USER).map_err(|e| e.to_string())
}

fn fallback_auth_path(app: &tauri::AppHandle) -> Result<PathBuf, String> {
    let dir = app.path().app_config_dir().map_err(|e| e.to_string())?;
    std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    Ok(dir.join("auth.json"))
}

fn read_fallback_auth(app: &tauri::AppHandle) -> Option<String> {
    let path = fallback_auth_path(app).ok()?;
    let contents = std::fs::read_to_string(path).ok()?;
    let trimmed = contents.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.to_string())
    }
}

fn remove_fallback_auth(app: &tauri::AppHandle) {
    if let Ok(path) = fallback_auth_path(app) {
        let _ = std::fs::remove_file(path);
    }
}

fn set_storage_backend(state: &StorageBackend, backend: &'static str) {
    if let Ok(mut guard) = state.0.lock() {
        *guard = backend;
    }
}

/// Store serialized auth tokens in the OS keychain, falling back to a 0600 local file
/// on environments without an active secret service (e.g. headless/minimal Linux desktops).
#[tauri::command]
fn auth_store(
    app: tauri::AppHandle,
    state: tauri::State<'_, StorageBackend>,
    value: String,
) -> Result<(), String> {
    if let Ok(e) = entry() {
        if e.set_password(&value).is_ok() {
            set_storage_backend(&state, "keychain");
            remove_fallback_auth(&app);
            return Ok(());
        }
    }

    let path = fallback_auth_path(&app)?;
    std::fs::write(&path, &value).map_err(|e| e.to_string())?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600))
            .map_err(|e| e.to_string())?;
    }
    set_storage_backend(&state, "file");
    Ok(())
}

#[tauri::command]
fn auth_load(
    app: tauri::AppHandle,
    state: tauri::State<'_, StorageBackend>,
) -> Result<Option<String>, String> {
    if let Ok(e) = entry() {
        match e.get_password() {
            Ok(value) => {
                set_storage_backend(&state, "keychain");
                return Ok(Some(value));
            }
            Err(keyring::Error::NoEntry) => {
                if let Some(value) = read_fallback_auth(&app) {
                    set_storage_backend(&state, "file");
                    return Ok(Some(value));
                }
                set_storage_backend(&state, "keychain");
                return Ok(None);
            }
            Err(_) => {}
        }
    }

    set_storage_backend(&state, "file");
    Ok(read_fallback_auth(&app))
}

#[tauri::command]
fn auth_clear(app: tauri::AppHandle) -> Result<(), String> {
    if let Ok(e) = entry() {
        let _ = e.delete_credential();
    }
    remove_fallback_auth(&app);
    Ok(())
}

/// A stable per-installation device id used to bind refresh tokens.
#[tauri::command]
fn get_device_id(app: tauri::AppHandle) -> Result<String, String> {
    let dir = app.path().app_config_dir().map_err(|e| e.to_string())?;
    std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let path = dir.join("device-id");
    if let Ok(existing) = std::fs::read_to_string(&path) {
        let trimmed = existing.trim();
        if !trimmed.is_empty() {
            return Ok(trimmed.to_string());
        }
    }
    let id = uuid::Uuid::new_v4().to_string();
    std::fs::write(&path, &id).map_err(|e| e.to_string())?;
    Ok(id)
}

#[tauri::command]
fn take_pending_ticket(state: tauri::State<'_, PendingTicket>) -> Option<String> {
    state.0.lock().ok().and_then(|mut guard| guard.take())
}

#[tauri::command]
fn get_desktop_info(state: tauri::State<'_, StorageBackend>) -> DesktopInfo {
    let storage = state.0.lock().map(|g| *g).unwrap_or("keychain");
    DesktopInfo {
        os: std::env::consts::OS,
        arch: std::env::consts::ARCH,
        version: env!("CARGO_PKG_VERSION"),
        storage,
    }
}

fn percent_decode(input: &str) -> String {
    let bytes = input.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%' && i + 2 < bytes.len() {
            if let (Some(hi), Some(lo)) = (hex_val(bytes[i + 1]), hex_val(bytes[i + 2])) {
                out.push((hi << 4) | lo);
                i += 3;
                continue;
            }
        }
        out.push(bytes[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

fn parse_ticket_from_url(url: &str) -> Option<String> {
    let trimmed = url.trim();
    let scheme_len = "pico-agent://".len();
    if trimmed.len() < scheme_len || !trimmed[..scheme_len].eq_ignore_ascii_case("pico-agent://") {
        return None;
    }
    let without_fragment = trimmed.split('#').next().unwrap_or(trimmed);
    let query = without_fragment.split('?').nth(1)?;
    for pair in query.split('&') {
        if let Some(("ticket", raw_value)) = pair.split_once('=') {
            let decoded = percent_decode(raw_value);
            let value = decoded.trim();
            if !value.is_empty() {
                return Some(value.to_string());
            }
        }
    }
    None
}

fn focus_main_window(app: &tauri::AppHandle) {
    if let Some(window) = app.get_webview_window("main") {
        let _ = window.unminimize();
        let _ = window.show();
        let _ = window.set_focus();
    }
}

/// Forward `pico-agent://auth?ticket=...` to the web layer and buffer it for cold starts.
fn handle_deep_link(app: &tauri::AppHandle, url: &str) {
    if let Some(ticket) = parse_ticket_from_url(url) {
        if let Ok(mut guard) = app.state::<PendingTicket>().0.lock() {
            *guard = Some(ticket.clone());
        }
        let _ = app.emit("auth-ticket", &ticket);
    }
    focus_main_window(app);
}

#[tauri::command]
fn local_agent_respond(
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

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .manage(PendingTicket(Mutex::new(None)))
        .manage(StorageBackend(Mutex::new("keychain")))
        .manage(LocalAgentState::new())
        .plugin(tauri_plugin_single_instance::init(|app, args, _cwd| {
            if let Some(url) = args
                .iter()
                .find(|arg| arg.len() >= 13 && arg[..13].eq_ignore_ascii_case("pico-agent://"))
            {
                handle_deep_link(app, url);
            } else {
                focus_main_window(app);
            }
        }))
        .plugin(tauri_plugin_deep_link::init())
        .invoke_handler(tauri::generate_handler![
            auth_store,
            auth_load,
            auth_clear,
            get_device_id,
            take_pending_ticket,
            get_desktop_info,
            validate_workspace_dir,
            pick_workspace_dir,
            local_agent_status,
            local_agent_start,
            local_agent_stop,
            local_agent_rpc,
            local_agent_respond
        ])
        .setup(|app| {
            let handle = app.handle().clone();
            for arg in std::env::args().skip(1) {
                if arg.len() >= 13 && arg[..13].eq_ignore_ascii_case("pico-agent://") {
                    handle_deep_link(&handle, &arg);
                    break;
                }
            }
            let open_handle = handle.clone();
            app.deep_link().on_open_url(move |event| {
                for url in event.urls() {
                    handle_deep_link(&open_handle, &url.to_string());
                }
            });
            Ok(())
        })
        .run(tauri::generate_context!())
        .expect("error while running pico-agent desktop");
}

#[cfg(test)]
mod tests {
    use super::{parse_ticket_from_url, validate_workspace_dir_inner};

    #[test]
    fn parses_standard_ticket() {
        assert_eq!(
            parse_ticket_from_url("pico-agent://auth?ticket=abc123def"),
            Some("abc123def".to_string())
        );
    }

    #[test]
    fn parses_ticket_with_extra_params_and_fragment() {
        assert_eq!(
            parse_ticket_from_url("pico-agent://auth?foo=1&ticket=deadbeef01&bar=2#done"),
            Some("deadbeef01".to_string())
        );
    }

    #[test]
    fn decodes_percent_encoded_ticket() {
        assert_eq!(
            parse_ticket_from_url("PICO-AGENT://auth?ticket=abc%2D123%5Fxyz"),
            Some("abc-123_xyz".to_string())
        );
    }

    #[test]
    fn rejects_missing_empty_and_wrong_scheme() {
        assert_eq!(parse_ticket_from_url("pico-agent://auth?foo=bar"), None);
        assert_eq!(parse_ticket_from_url("pico-agent://auth?ticket="), None);
        assert_eq!(parse_ticket_from_url("pico-agent://auth?ticket=%20%20"), None);
        assert_eq!(parse_ticket_from_url("https://example.com?ticket=abc"), None);
    }

    #[test]
    fn validates_workspace_directory() {
        assert!(validate_workspace_dir_inner(".").is_ok());
        assert!(validate_workspace_dir_inner("").is_err());
        assert!(validate_workspace_dir_inner("/nonexistent-pico-dir-xyz").is_err());
    }
}
