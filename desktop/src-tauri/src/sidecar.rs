use std::path::{Path, PathBuf};

pub(crate) fn validate_sandbox_mode(s: &str) -> Result<&str, String> {
    match s {
        "read-only" | "workspace-write" | "danger-full-access" => Ok(s),
        _ => Err(format!("Invalid sandbox mode: {s}")),
    }
}

pub(crate) fn validate_approval_policy(s: &str) -> Result<&str, String> {
    match s {
        "untrusted" | "on-failure" | "on-request" | "never" => Ok(s),
        _ => Err(format!("Invalid approval policy: {s}")),
    }
}

const BACKEND_BINARY_NAMES: [&str; 4] = [
    "pico-agent-sidecar",
    "pico-agent-sidecar.exe",
    "pico-agent",
    "pico-agent.exe",
];

pub(crate) fn find_backend_next_to(exe: &Path) -> Option<PathBuf> {
    let dir = exe.parent()?;
    let exe_self = std::fs::canonicalize(exe).ok();
    for name in BACKEND_BINARY_NAMES {
        let candidate = dir.join(name);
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

pub(crate) fn find_backend_in_paths(path_var: &std::ffi::OsStr, exe: Option<&Path>) -> Option<PathBuf> {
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

/// Walk up from the executable's directory looking for `<ancestor>/build/pico-agent`.
/// Relative to the *exe* instead of the process CWD: dev runs and launchers
/// started from unrelated directories must still find the repo backend.
pub(crate) fn find_backend_from_exe_ancestors(exe: &Path) -> Option<PathBuf> {
    let mut base = exe.parent()?.to_path_buf();
    for _ in 0..5 {
        let candidate = base.join("build/pico-agent");
        if candidate.is_file() {
            return Some(std::fs::canonicalize(&candidate).unwrap_or(candidate));
        }
        if !base.pop() {
            break;
        }
    }
    None
}

pub(crate) fn resolve_pico_agent_binary() -> Result<PathBuf, String> {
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
        if let Some(found) = find_backend_from_exe_ancestors(exe) {
            return Ok(found);
        }
    }
    if let Some(path_var) = std::env::var_os("PATH") {
        if let Some(found) = find_backend_in_paths(&path_var, current_exe.as_deref()) {
            return Ok(found);
        }
    }
    Err("pico-agent executable not found; please build build/pico-agent or set PICO_AGENT_BIN".to_string())
}

pub(crate) fn json_rpc_id_as_u64(val: &serde_json::Value) -> Option<u64> {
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
