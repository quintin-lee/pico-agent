//! System tray icon and context menu for the desktop shell.

use tauri::{
    menu::{Menu, MenuItem},
    tray::{MouseButton, MouseButtonState, TrayIconBuilder, TrayIconEvent},
};
use tauri_plugin_autostart::ManagerExt;

const MENU_SHOW: &str = "tray-show";
const MENU_AGENT_ON: &str = "tray-autostart-on";
const MENU_AGENT_OFF: &str = "tray-autostart-off";
const MENU_QUIT: &str = "tray-quit";

/// Show and focus the main window; shared by tray clicks and notification taps.
pub(crate) fn focus_main_window_from_tray(app: &tauri::AppHandle) {
    crate::deep_link::focus_main_window(app);
}

pub(crate) fn setup(app: &tauri::AppHandle) -> tauri::Result<()> {
    let show = MenuItem::with_id(app, MENU_SHOW, "Show pico-agent", true, None::<&str>)?;
    let autostart_on = MenuItem::with_id(app, MENU_AGENT_ON, "Start on login", true, None::<&str>)?;
    let autostart_off =
        MenuItem::with_id(app, MENU_AGENT_OFF, "Stop auto-start", true, None::<&str>)?;
    let quit = MenuItem::with_id(app, MENU_QUIT, "Quit", true, None::<&str>)?;
    let menu = Menu::with_items(app, &[&show, &autostart_on, &autostart_off, &quit])?;

    let mut builder = TrayIconBuilder::with_id("main")
        .tooltip("pico-agent")
        .menu(&menu)
        .on_menu_event(|app, event| match event.id.as_ref() {
            MENU_SHOW => focus_main_window_from_tray(app),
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
    if let Some(icon) = app.default_window_icon().cloned() {
        builder = builder.icon(icon);
    }
    builder.build(app)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn menu_ids_are_distinct() {
        let ids = [MENU_SHOW, MENU_AGENT_ON, MENU_AGENT_OFF, MENU_QUIT];
        let mut sorted = ids.to_vec();
        sorted.sort_unstable();
        let count = sorted.len();
        sorted.dedup();
        assert_eq!(count, sorted.len());
    }
}