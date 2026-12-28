mod auth;
mod deep_link;
#[path = "sidecar_tests.rs"]
#[cfg(test)]
mod sidecar_tests;
mod editor;
mod jsonrpc_route;
mod local_agent;
#[path = "local_agent_cmd.rs"]
mod local_agent_cmd;
#[path = "local_agent_tests.rs"]
#[cfg(test)]
mod local_agent_tests;
mod sidecar;
mod system_bridge;
mod tray;
#[cfg(desktop)]
mod updater;
mod workspace;
mod workspace_host_reap;
mod workspace_host;

use tauri::Manager;
use tauri_plugin_autostart::MacosLauncher;
use tauri_plugin_deep_link::DeepLinkExt;
use tauri_plugin_notification::NotificationExt;

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .manage(deep_link::PendingTicket::new())
        .manage(auth::StorageBackend::new())
        .manage(local_agent::LocalAgentState::new())
        .manage(workspace_host::WorkspaceHostState::new())
        .manage(system_bridge::SystemBridge::new())
        .manage(updater::PendingUpdate(std::sync::Mutex::new(None)))
        .plugin(tauri_plugin_single_instance::init(|app, args, _cwd| {
            if let Some(url) = args
                .iter()
                .find(|arg| deep_link::has_pico_scheme(arg))
            {
                deep_link::handle_deep_link(app, url);
            } else {
                deep_link::focus_main_window(app);
            }
        }))
        .plugin(tauri_plugin_deep_link::init())
        .plugin(tauri_plugin_notification::init())
        .plugin(tauri_plugin_autostart::init(
            MacosLauncher::LaunchAgent,
            None,
        ))
        .plugin(tauri_plugin_process::init())
        .invoke_handler(tauri::generate_handler![
            auth::auth_store,
            auth::auth_load,
            auth::auth_clear,
            auth::get_device_id,
            deep_link::take_pending_ticket,
            auth::get_desktop_info,
            workspace::validate_workspace_dir,
            workspace::pick_workspace_dir,
            local_agent_cmd::local_agent_status,
            local_agent_cmd::local_agent_start,
            local_agent_cmd::local_agent_stop,
            local_agent_cmd::local_agent_rpc,
            local_agent_cmd::local_agent_respond,
            workspace_host::workspace_host_status,
            workspace_host::workspace_host_start,
            workspace_host::workspace_host_stop,
            workspace_host::workspace_host_rpc,
            editor::list_available_editors,
            editor::open_in_editor,
            #[cfg(desktop)]
            updater::check_for_update,
            #[cfg(desktop)]
            updater::install_update
        ])
        .setup(|app| {
            let handle = app.handle().clone();
            #[cfg(desktop)]
            {
                app.handle()
                    .plugin(tauri_plugin_updater::Builder::new().build())?;
                updater::spawn_startup_check(handle.clone());
            }
            let action_handle = handle.clone();
            let _ = app
                .notification()
                .on_action(move |_action| tray::focus_main_window_from_tray(&action_handle));
            // macOS gates notifications behind a one-time system prompt; ask
            // early (at startup) so the first approval/update notification is
            // not silently dropped while the user is elsewhere. Desktop
            // platforms resolve this as Granted without prompting.
            #[cfg(target_os = "macos")]
            {
                let perm_handle = handle.clone();
                tauri::async_runtime::spawn(async move {
                    use tauri_plugin_notification::NotificationExt;
                    match perm_handle.notification().request_permission() {
                        Ok(state) => {
                            tracing::info!(?state, "macOS notification permission resolved");
                        }
                        Err(err) => {
                            tracing::warn!(?err, "failed to request macOS notification permission");
                        }
                    }
                });
            }
            tray::setup(&handle)?;
            for arg in std::env::args().skip(1) {
                if deep_link::has_pico_scheme(&arg) {
                    deep_link::handle_deep_link(&handle, &arg);
                    break;
                }
            }
            let open_handle = handle.clone();
            app.deep_link().on_open_url(move |event| {
                for url in event.urls() {
                    deep_link::handle_deep_link(&open_handle, &url.to_string());
                }
            });
            Ok(())
        })
        .build(tauri::generate_context!())
        .expect("error while building pico-agent desktop")
        .run(|app, event| {
            if matches!(event, tauri::RunEvent::Exit) {
                app.state::<workspace_host::WorkspaceHostState>().stop_sync();
                app.state::<local_agent::LocalAgentState>().stop_sync();
            }
        });
}
