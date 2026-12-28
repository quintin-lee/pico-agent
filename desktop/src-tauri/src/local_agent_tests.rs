use crate::sidecar::{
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