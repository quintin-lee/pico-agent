use crate::sidecar::{find_backend_from_exe_ancestors, find_backend_next_to};
use std::path::PathBuf;
use std::sync::atomic::{AtomicU32, Ordering};

fn temp_test_dir(name: &str) -> PathBuf {
    static COUNTER: AtomicU32 = AtomicU32::new(0);
    let dir = std::env::temp_dir().join(format!(
        "pico-agent-sidecar-{}-{}-{}",
        name,
        std::process::id(),
        COUNTER.fetch_add(1, Ordering::SeqCst)
    ));
    std::fs::create_dir_all(&dir).expect("create temp test dir");
    dir
}

#[test]
fn finds_backend_from_exe_ancestors_not_cwd() {
    // Simulate a dev-run layout: <root>/build/pico-agent with the executable
    // at <root>/desktop/src-tauri/target/debug/pico-agent-desktop. Resolution
    // must walk up from the exe, not the process CWD.
    let root = temp_test_dir("exe-ancestor");
    let build = root.join("build");
    std::fs::create_dir_all(&build).unwrap();
    let backend = build.join("pico-agent");
    std::fs::write(&backend, b"backend").unwrap();
    let exe_dir = root.join("desktop/src-tauri/target/debug");
    std::fs::create_dir_all(&exe_dir).unwrap();
    let exe = exe_dir.join("pico-agent-desktop");
    std::fs::write(&exe, b"gui").unwrap();

    let found = find_backend_from_exe_ancestors(&exe);
    assert_eq!(found, Some(backend));
    std::fs::remove_dir_all(&root).ok();
}

#[test]
fn stops_at_first_ancestor_with_backend() {
    let root = temp_test_dir("nearest-ancestor");
    for rel in ["build", "desktop/build", "desktop/src-tauri/build"] {
        std::fs::create_dir_all(root.join(rel)).unwrap();
        std::fs::write(root.join(rel).join("pico-agent"), b"x").unwrap();
    }
    let exe_dir = root.join("desktop/src-tauri/target/debug");
    std::fs::create_dir_all(&exe_dir).unwrap();
    let exe = exe_dir.join("pico-agent-desktop");
    std::fs::write(&exe, b"gui").unwrap();

    let found = find_backend_from_exe_ancestors(&exe).unwrap();
    assert!(found.starts_with(root.join("desktop/src-tauri/build")));
    std::fs::remove_dir_all(&root).ok();
}

#[test]
fn returns_none_when_no_ancestor_has_backend() {
    let root = temp_test_dir("no-backend");
    let exe_dir = root.join("a/b/c/d/e");
    std::fs::create_dir_all(&exe_dir).unwrap();
    let exe = exe_dir.join("pico-agent-desktop");
    std::fs::write(&exe, b"gui").unwrap();
    assert_eq!(find_backend_from_exe_ancestors(&exe), None);
    std::fs::remove_dir_all(&root).ok();
}

#[test]
fn backend_next_to_prefers_sidecar_name_and_skips_self() {
    let dir = temp_test_dir("next-to");
    let exe = dir.join("pico-agent-desktop");
    std::fs::write(&exe, b"gui").unwrap();
    std::fs::write(dir.join("pico-agent"), b"plain").unwrap();
    let sidecar = dir.join("pico-agent-sidecar");
    std::fs::write(&sidecar, b"backend").unwrap();
    assert_eq!(find_backend_next_to(&exe), Some(sidecar.clone()));
    std::fs::remove_dir_all(&dir).ok();
}