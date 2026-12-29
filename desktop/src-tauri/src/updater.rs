//! Self-update via tauri-plugin-updater: startup version check, native
//! notification on discovery, and install-with-relaunch on demand.
//!
//! Update artifacts are signed: the updater public key lives in
//! `tauri.conf.json`, while bundling requires the private key in the
//! `TAURI_SIGNING_PRIVATE_KEY` environment variable (see build-desktop.sh).

use serde::Serialize;
use tauri::Manager;
use tauri_plugin_notification::NotificationExt;
#[cfg(desktop)]
use tauri::Window;
#[cfg(desktop)]
use tauri_plugin_updater::UpdaterExt;

/// Delay before the first startup check so the window/tray settle first.
const STARTUP_CHECK_DELAY_SECS: u64 = 30;

/// Holds the pending update so `check` and `install` are two separate IPC
/// calls; `tauri_plugin_updater::Update` is not `Clone`.
#[cfg(desktop)]
pub(crate) struct PendingUpdate(pub(crate) std::sync::Mutex<Option<tauri_plugin_updater::Update>>);

#[derive(Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub(crate) struct UpdateInfo {
    pub version: String,
    pub current_version: String,
    pub notes: Option<String>,
}

fn notify_update_available(app: &tauri::AppHandle, info: &UpdateInfo) {
    let _ = app
        .notification()
        .builder()
        .title("pico-agent update available")
        .body(format!(
            "Version {} is available (current {}). Use the tray menu to install.",
            info.version, info.current_version
        ))
        .id(0)
        .show();
}

/// Check once, remember the pending update, and surface it as a native
/// notification. Idempotent: repeated calls simply refresh the pending slot.
#[cfg(desktop)]
pub(crate) async fn check_and_store(
    app: &tauri::AppHandle,
    pending: &PendingUpdate,
) -> Result<Option<UpdateInfo>, String> {
    let update = app
        .updater()
        .map_err(|e| format!("updater unavailable: {e}"))?
        .check()
        .await
        .map_err(|e| format!("update check failed: {e}"))?;
    let info = update.as_ref().map(|u| UpdateInfo {
        version: u.version.clone(),
        current_version: u.current_version.clone(),
        notes: u.body.clone(),
    });
    if update.is_some() {
        if let Some(info) = &info {
            notify_update_available(app, info);
        }
        *pending
            .0
            .lock()
            .map_err(|_| "updater state lock poisoned".to_string())? = update;
    }
    Ok(info)
}

/// Fire-and-forget startup check after a short delay.
#[cfg(desktop)]
pub(crate) fn spawn_startup_check(handle: tauri::AppHandle) {
    tauri::async_runtime::spawn(async move {
        tauri::async_runtime::spawn_blocking(|| {
            std::thread::sleep(std::time::Duration::from_secs(STARTUP_CHECK_DELAY_SECS));
        })
        .await
        .ok();
        let pending = handle.state::<PendingUpdate>();
        if let Err(err) = check_and_store(&handle, &pending).await {
            tracing::debug!(%err, "startup update check failed");
        }
    });
}

/// Manually trigger the same check as the startup pass (menu / frontend).
#[tauri::command]
#[cfg(desktop)]
pub(crate) async fn check_for_update(
    app: tauri::AppHandle,
    pending: tauri::State<'_, PendingUpdate>,
) -> Result<Option<UpdateInfo>, String> {
    check_and_store(&app, &pending).await
}

/// Downloads the pending update in the background and restarts on success.
#[tauri::command]
#[cfg(desktop)]
pub(crate) async fn install_update(window: Window) -> Result<(), String> {
    let update = window
        .app_handle()
        .state::<PendingUpdate>()
        .0
        .lock()
        .map_err(|_| "updater state lock poisoned".to_string())?
        .take()
        .ok_or_else(|| "no pending update; run a check first".to_string())?;
    let app = window.app_handle().clone();
    tauri::async_runtime::spawn(async move {
        if let Err(err) = update.download_and_install(|_chunk, _total| {}, || {}).await {
            tracing::error!(?err, "failed to install update");
            let _ = app
                .notification()
                .builder()
                .title("pico-agent: update install failed")
                .body(err.to_string())
                .id(0)
                .show();
            // A failed install leaves the current version in place; restarting
            // would only drop the user's session without applying anything.
            return;
        }
        // On Windows the process exits during install; restart is a no-op there.
        app.restart();
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn update_info_serializes_camel_case() {
        let info = UpdateInfo {
            version: "0.2.0".into(),
            current_version: "0.1.0".into(),
            notes: Some("bugfixes".into()),
        };
        let json = serde_json::to_value(&info).unwrap();
        assert_eq!(json["currentVersion"], "0.1.0");
        assert_eq!(json["notes"], "bugfixes");
    }

    #[cfg(desktop)]
    #[test]
    fn pending_update_starts_empty() {
        let pending = PendingUpdate(std::sync::Mutex::new(None));
        assert!(pending.0.lock().unwrap().is_none());
    }
}