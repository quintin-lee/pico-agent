use std::sync::Mutex;
use tauri::{Emitter, Manager};

pub(crate) struct PendingTicket(Mutex<Option<String>>);

impl PendingTicket {
    pub(crate) fn new() -> Self {
        Self(Mutex::new(None))
    }
}

#[tauri::command]
pub(crate) fn take_pending_ticket(state: tauri::State<'_, PendingTicket>) -> Option<String> {
    state.0.lock().ok().and_then(|mut guard| guard.take())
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

pub(crate) fn has_pico_scheme(s: &str) -> bool {
    s.as_bytes()
        .get(..13)
        .is_some_and(|p| p.eq_ignore_ascii_case(b"pico-agent://"))
}

fn parse_ticket_from_url(url: &str) -> Option<String> {
    let trimmed = url.trim();
    let scheme_len = "pico-agent://".len();
    if !has_pico_scheme(trimmed) {
        return None;
    }
    let without_fragment = trimmed.split('#').next().unwrap_or(trimmed);
    let rest = &without_fragment[scheme_len..];
    let (authority_and_path, query) = rest.split_once('?')?;
    let host = authority_and_path.split('/').next().unwrap_or("");
    if !host.eq_ignore_ascii_case("auth") {
        return None;
    }
    for pair in query.split('&') {
        if let Some(("ticket", raw_value)) = pair.split_once('=') {
            let decoded = percent_decode(raw_value);
            let value = decoded.trim();
            if !value.is_empty()
                && value.len() <= 512
                && value.bytes().all(|b| b > 0x20 && b < 0x7f)
            {
                return Some(value.to_string());
            }
        }
    }
    None
}

pub(crate) fn focus_main_window(app: &tauri::AppHandle) {
    if let Some(window) = app.get_webview_window("main") {
        let _ = window.unminimize();
        let _ = window.show();
        let _ = window.set_focus();
    }
}

/// Forward `pico-agent://auth?ticket=...` to the web layer and buffer it for cold starts.
pub(crate) fn handle_deep_link(app: &tauri::AppHandle, url: &str) {
    if let Some(ticket) = parse_ticket_from_url(url) {
        if let Ok(mut guard) = app.state::<PendingTicket>().0.lock() {
            *guard = Some(ticket.clone());
        }
        let _ = app.emit("auth-ticket", &ticket);
    }
    focus_main_window(app);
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
        assert_eq!(parse_ticket_from_url("pico-agent://other?ticket=abc"), None);
        assert_eq!(parse_ticket_from_url("https://example.com?ticket=abc"), None);
    }

    #[test]
    fn handles_non_ascii_urls_without_panicking() {
        assert_eq!(parse_ticket_from_url("测试路径测试"), None);
        assert_eq!(parse_ticket_from_url("测试路径测试?ticket=abc"), None);
    }
}
