//! Shared JSON-RPC stdio line routing for the sidecar channels (thread host
//! and local coding agent). Both channels parse responses into pending RPC
//! waiters and forward server notifications; only the side effect on a
//! notification differs (host: emit to the webview; agent: native
//! notification + emit), so the routing core lives here once.

use std::collections::HashMap;
use std::sync::{Arc, Condvar, Mutex};

use crate::sidecar::json_rpc_id_as_u64;

pub(crate) type RpcWaiter = Arc<(Mutex<Option<Result<serde_json::Value, String>>>, Condvar)>;

/// Outcome of routing one stdio line.
#[derive(Debug)]
pub(crate) enum RoutedLine {
    /// A response was delivered to a pending waiter (or an unknown id arrived).
    Response,
    /// A server notification worth forwarding upstream.
    Notification(serde_json::Value),
    /// Empty / unparseable line: nothing to do.
    Ignored,
}

/// Parse one JSON-RPC line: deliver responses to pending waiters and surface
/// notifications. Shared by the workspace host and the local agent channels.
pub(crate) fn route_jsonrpc_line(
    pending: &Arc<Mutex<HashMap<u64, RpcWaiter>>>,
    line: &str,
) -> RoutedLine {
    let trimmed = line.trim();
    if trimmed.is_empty() {
        return RoutedLine::Ignored;
    }
    let Ok(val) = serde_json::from_str::<serde_json::Value>(trimmed) else {
        return RoutedLine::Ignored;
    };
    if let Some(id_num) = val.get("id").and_then(json_rpc_id_as_u64) {
        if val.get("result").is_some() || val.get("error").is_some() {
            let waiter = pending.lock().ok().and_then(|mut map| map.remove(&id_num));
            if let Some(w) = waiter {
                let outcome = if let Some(err) = val.get("error") {
                    let msg = err
                        .get("message")
                        .and_then(|m| m.as_str())
                        .unwrap_or("JSON-RPC error")
                        .to_string();
                    Err(msg)
                } else {
                    Ok(val.get("result").cloned().unwrap_or(serde_json::Value::Null))
                };
                if let Ok(mut slot) = w.0.lock() {
                    *slot = Some(outcome);
                }
                w.1.notify_all();
            }
            return RoutedLine::Response;
        }
    }
    if val.get("method").is_some() {
        return RoutedLine::Notification(val);
    }
    RoutedLine::Ignored
}

#[cfg(test)]
mod tests {
    use super::*;

    fn fresh_pending() -> Arc<Mutex<HashMap<u64, RpcWaiter>>> {
        Arc::new(Mutex::new(HashMap::new()))
    }

    #[test]
    fn delivers_response_to_waiter() {
        let pending = fresh_pending();
        let waiter: RpcWaiter = Arc::new((Mutex::new(None), Condvar::new()));
        pending.lock().unwrap().insert(42, Arc::clone(&waiter));

        assert!(matches!(
            route_jsonrpc_line(&pending, r#"{"jsonrpc":"2.0","id":42,"result":{"ok":true}}"#),
            RoutedLine::Response
        ));
        let got = waiter.0.lock().unwrap().take().unwrap().unwrap();
        assert_eq!(got, serde_json::json!({ "ok": true }));
        assert!(pending.lock().unwrap().is_empty());
    }

    #[test]
    fn delivers_error_message_to_waiter() {
        let pending = fresh_pending();
        let waiter: RpcWaiter = Arc::new((Mutex::new(None), Condvar::new()));
        pending.lock().unwrap().insert(7, Arc::clone(&waiter));

        route_jsonrpc_line(
            &pending,
            r#"{"jsonrpc":"2.0","id":7,"error":{"message":"boom"}}"#,
        );
        let err = waiter.0.lock().unwrap().take().unwrap().unwrap_err();
        assert_eq!(err, "boom");
    }

    #[test]
    fn surfaces_notification_lines() {
        let pending = fresh_pending();
        match route_jsonrpc_line(
            &pending,
            r#"{"jsonrpc":"2.0","method":"thread/updated","params":{}}"#,
        ) {
            RoutedLine::Notification(v) => {
                assert_eq!(v.get("method").and_then(|m| m.as_str()), Some("thread/updated"));
            }
            other => panic!("expected notification, got {:?}", other),
        }
    }

    #[test]
    fn ignores_blank_and_garbage_lines() {
        let pending = fresh_pending();
        assert!(matches!(route_jsonrpc_line(&pending, "  "), RoutedLine::Ignored));
        assert!(matches!(route_jsonrpc_line(&pending, "not json"), RoutedLine::Ignored));
        assert!(matches!(
            route_jsonrpc_line(&pending, r#"{"jsonrpc":"2.0"}"#),
            RoutedLine::Ignored
        ));
    }

    #[test]
    fn unknown_response_id_is_dropped_silently() {
        let pending = fresh_pending();
        assert!(matches!(
            route_jsonrpc_line(&pending, r#"{"jsonrpc":"2.0","id":99,"result":1}"#),
            RoutedLine::Response
        ));
    }
}