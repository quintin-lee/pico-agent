use std::path::PathBuf;
use std::sync::Mutex;
use tauri::{Emitter, Manager};
use tauri_plugin_deep_link::DeepLinkExt;

const KEYRING_SERVICE: &str = "pico-agent";
const KEYRING_USER: &str = "auth";

struct PendingTicket(Mutex<Option<String>>);
struct StorageBackend(Mutex<&'static str>);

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

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .manage(PendingTicket(Mutex::new(None)))
        .manage(StorageBackend(Mutex::new("keychain")))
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
            get_desktop_info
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
    use super::parse_ticket_from_url;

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
}
