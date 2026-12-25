use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use tauri::Manager;

const KEYRING_SERVICE: &str = "pico-agent";
const KEYRING_USER: &str = "auth";

pub(crate) struct StorageBackend(Arc<Mutex<&'static str>>);

impl StorageBackend {
    pub(crate) fn new() -> Self {
        Self(Arc::new(Mutex::new("keychain")))
    }
}

#[derive(serde::Serialize)]
pub(crate) struct DesktopInfo {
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

fn set_storage_backend(state: &Arc<Mutex<&'static str>>, backend: &'static str) {
    if let Ok(mut guard) = state.lock() {
        *guard = backend;
    }
}

/// Store serialized auth tokens in the OS keychain, falling back to a 0600 local file
/// on environments without an active secret service (e.g. headless/minimal Linux desktops).
#[tauri::command]
pub(crate) async fn auth_store(
    app: tauri::AppHandle,
    state: tauri::State<'_, StorageBackend>,
    value: String,
) -> Result<(), String> {
    let backend = Arc::clone(&state.0);
    tauri::async_runtime::spawn_blocking(move || auth_store_sync(app, backend, value))
        .await
        .map_err(|e| format!("Failed to join auth_store task: {e}"))?
}

fn auth_store_sync(
    app: tauri::AppHandle,
    state: Arc<Mutex<&'static str>>,
    value: String,
) -> Result<(), String> {
    if let Ok(e) = entry() {
        if e.set_password(&value).is_ok() {
            set_storage_backend(&state, "keychain");
            remove_fallback_auth(&app);
            return Ok(());
        }
        // Best-effort clear to prevent a stale keychain entry from shadowing the new file.
        let _ = e.delete_credential();
    }

    let path = fallback_auth_path(&app)?;
    #[cfg(unix)]
    {
        use std::fs::OpenOptions;
        use std::io::Write;
        use std::os::unix::fs::OpenOptionsExt;
        if let Ok(meta) = std::fs::symlink_metadata(&path) {
            if meta.file_type().is_symlink() {
                return Err("Refusing to write auth file through symlink".to_string());
            }
        }
        let tmp_name = format!(
            ".{}.tmp.{}.{}",
            path.file_name()
                .and_then(|n| n.to_str())
                .unwrap_or("auth.json"),
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_nanos())
                .unwrap_or(0)
        );
        let tmp_path = path
            .parent()
            .map(|p| p.join(&tmp_name))
            .unwrap_or_else(|| std::path::PathBuf::from(&tmp_name));
        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&tmp_path)
            .map_err(|e| e.to_string())?;
        if let Err(e) = file.write_all(value.as_bytes()).and_then(|_| file.sync_all()) {
            drop(file);
            let _ = std::fs::remove_file(&tmp_path);
            return Err(e.to_string());
        }
        drop(file);
        if let Err(e) = std::fs::rename(&tmp_path, &path) {
            let _ = std::fs::remove_file(&tmp_path);
            return Err(e.to_string());
        }
    }
    #[cfg(not(unix))]
    {
        std::fs::write(&path, &value).map_err(|e| e.to_string())?;
    }
    set_storage_backend(&state, "file");
    Ok(())
}

#[tauri::command]
pub(crate) async fn auth_load(
    app: tauri::AppHandle,
    state: tauri::State<'_, StorageBackend>,
) -> Result<Option<String>, String> {
    let backend = Arc::clone(&state.0);
    tauri::async_runtime::spawn_blocking(move || auth_load_sync(app, backend))
        .await
        .map_err(|e| format!("Failed to join auth_load task: {e}"))?
}

fn auth_load_sync(
    app: tauri::AppHandle,
    state: Arc<Mutex<&'static str>>,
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
pub(crate) async fn auth_clear(app: tauri::AppHandle) -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(move || {
        if let Ok(e) = entry() {
            let _ = e.delete_credential();
        }
        remove_fallback_auth(&app);
        Ok(())
    })
    .await
    .map_err(|e| format!("Failed to join auth_clear task: {e}"))?
}

/// A stable per-installation device id used to bind refresh tokens.
#[tauri::command]
pub(crate) async fn get_device_id(app: tauri::AppHandle) -> Result<String, String> {
    tauri::async_runtime::spawn_blocking(move || {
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
    })
    .await
    .map_err(|e| format!("Failed to join get_device_id task: {e}"))?
}

#[tauri::command]
pub(crate) fn get_desktop_info(state: tauri::State<'_, StorageBackend>) -> DesktopInfo {
    let storage = state.0.lock().map(|g| *g).unwrap_or("keychain");
    DesktopInfo {
        os: std::env::consts::OS,
        arch: std::env::consts::ARCH,
        version: env!("CARGO_PKG_VERSION"),
        storage,
    }
}
