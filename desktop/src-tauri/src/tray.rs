//! System tray icon and context menu for the desktop shell.

use tauri::{
    menu::{Menu, MenuItem},
    tray::{MouseButton, MouseButtonState, TrayIconBuilder, TrayIconEvent},
    Manager,
};
use tauri_plugin_autostart::ManagerExt;

const MENU_SHOW: &str = "tray-show";
const MENU_UPDATE: &str = "tray-check-update";
const MENU_AGENT_ON: &str = "tray-autostart-on";
const MENU_AGENT_OFF: &str = "tray-autostart-off";
const MENU_QUIT: &str = "tray-quit";

/// Show and focus the main window; shared by tray clicks and notification taps.
pub(crate) fn focus_main_window_from_tray(app: &tauri::AppHandle) {
    crate::deep_link::focus_main_window(app);
}

pub(crate) fn setup(app: &tauri::AppHandle) -> tauri::Result<()> {
    let show = MenuItem::with_id(app, MENU_SHOW, "Show pico-agent", true, None::<&str>)?;
    let check_update =
        MenuItem::with_id(app, MENU_UPDATE, "Check for updates", true, None::<&str>)?;
    let autostart_on = MenuItem::with_id(app, MENU_AGENT_ON, "Start on login", true, None::<&str>)?;
    let autostart_off =
        MenuItem::with_id(app, MENU_AGENT_OFF, "Stop auto-start", true, None::<&str>)?;
    let quit = MenuItem::with_id(app, MENU_QUIT, "Quit", true, None::<&str>)?;
    let menu = Menu::with_items(
        app,
        &[&show, &check_update, &autostart_on, &autostart_off, &quit],
    )?;

    let mut builder = TrayIconBuilder::with_id("main")
        .tooltip("pico-agent")
        .menu(&menu)
        .on_menu_event(|app, event| match event.id.as_ref() {
            MENU_SHOW => focus_main_window_from_tray(app),
            MENU_UPDATE => {
                #[cfg(desktop)]
                spawn_manual_update_check(app);
            }
            MENU_AGENT_ON => {
                let _ = app.autolaunch().enable();
            }
            MENU_AGENT_OFF => {
                let _ = app.autolaunch().disable();
            }
            MENU_QUIT => app.exit(0),
            _ => {}
        })
        .on_tray_icon_event(|tray, event| {
            if let TrayIconEvent::Click {
                button: MouseButton::Left,
                button_state: MouseButtonState::Up,
                ..
            } = event
            {
                let tray_app = tray.app_handle();
                focus_main_window_from_tray(&tray_app);
            }
        });
    // Prefer the dedicated monochrome tray silhouette (reads well at 16–22px
    // on all platforms); fall back to the app icon if decoding fails.
    match tauri::image::Image::from_bytes(include_bytes!("../icons/tray-22.png")) {
        Ok(img) => builder = builder.icon(img),
        Err(err) => {
            tracing::warn!(?err, "failed to load tray icon; using window icon");
            if let Some(icon) = app.default_window_icon().cloned() {
                builder = builder.icon(icon);
            }
        }
    }
    builder.build(app)?;
    Ok(())
}

/// Tray-initiated update check: reuse the updater state and post the result
/// as a native notification (tray callbacks have no frontend window).
#[cfg(desktop)]
fn spawn_manual_update_check(app: &tauri::AppHandle) {
    let handle = app.clone();
    tauri::async_runtime::spawn(async move {
        let pending = handle.state::<crate::updater::PendingUpdate>();
        match crate::updater::check_and_store(&handle, &pending).await {
            Ok(None) => {
                let _ = tauri_plugin_notification::NotificationExt::notification(&handle)
                    .builder()
                    .title("pico-agent")
                    .body("You are on the latest version.")
                    .id(0)
                    .show();
            }
            Ok(Some(info)) => {
                let _ = info;
                // check_and_store already posted the "update available" notification.
            }
            Err(err) => {
                let _ = tauri_plugin_notification::NotificationExt::notification(&handle)
                    .builder()
                    .title("pico-agent: update check failed")
                    .body(err)
                    .id(0)
                    .show();
            }
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn menu_ids_are_distinct() {
        let ids = [MENU_SHOW, MENU_UPDATE, MENU_AGENT_ON, MENU_AGENT_OFF, MENU_QUIT];
        let mut sorted = ids.to_vec();
        sorted.sort_unstable();
        let count = sorted.len();
        sorted.dedup();
        assert_eq!(count, sorted.len());
    }
}