//! Bridges sidecar JSON-RPC notifications (`local-agent-event` /
//! `workspace-host-event` producers) to native OS notifications.
//!
//! Approval notifications keep a `request_id -> notification id` mapping so
//! the notification can be dismissed once the request is resolved.

use std::collections::HashMap;
use std::sync::atomic::{AtomicI32, Ordering};
use std::sync::Mutex;

use tauri_plugin_notification::NotificationExt;

/// Approval notifications are only removed explicitly on resolution, so the
/// tracked map needs a growth guard.
const MAX_TRACKED_IDS: usize = 64;

pub(crate) struct SystemBridge {
    pending: Mutex<HashMap<String, i32>>,
    next_id: AtomicI32,
}

impl SystemBridge {
    pub(crate) fn new() -> Self {
        Self {
            pending: Mutex::new(HashMap::new()),
            next_id: AtomicI32::new(1),
        }
    }

    /// Map a sidecar notification to a native notification, if interesting.
    fn classify(
        source: &str,
        method: &str,
        params: &serde_json::Value,
    ) -> Option<(String, String, String, bool)> {
        let get = |key: &str| {
            params
                .get(key)
                .and_then(|v| v.as_str())
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(str::to_string)
        };
        match method {
            "approval/request" | "mcpServer/elicitation/request" => {
                let id = get("request_id")?;
                let title = if method == "mcpServer/elicitation/request" {
                    "pico-agent: input needed".to_string()
                } else {
                    format!(
                        "pico-agent: approval needed — {}",
                        get("tool_name").unwrap_or_default()
                    )
                };
                let body = get("summary")
                    .or_else(|| get("message"))
                    .or_else(|| get("command"))
                    .unwrap_or_else(|| format!("Waiting for your decision ({id})"));
                Some((id, title, body, true))
            }
            "turn/done" => {
                let reason = get("finish_reason").unwrap_or_else(|| "stop".to_string());
                let body = match reason.as_str() {
                    "cancelled" => "Turn cancelled".to_string(),
                    "stop" | "end_turn" => "Turn completed".to_string(),
                    other => format!("Turn finished ({other})"),
                };
                Some(("turn-done".into(), "pico-agent".into(), body, false))
            }
            "turn/error" => {
                let body = get("message").unwrap_or_else(|| "Turn failed".to_string());
                Some(("turn-error".into(), "pico-agent: error".into(), body, false))
            }
            "agent/exited" | "host/exited" => {
                let label = if source == "local_agent" {
                    "Local coding agent"
                } else {
                    "Workspace host"
                };
                Some((
                    format!("{source}-exited"),
                    "pico-agent".into(),
                    format!("{label} exited"),
                    false,
                ))
            }
            _ => None,
        }
    }

    /// Post a native notification for a sidecar notification payload.
    pub(crate) fn handle(&self, app: &tauri::AppHandle, source: &str, event: &serde_json::Value) {
        let Some(method) = event.get("method").and_then(|v| v.as_str()) else {
            return;
        };
        let empty = serde_json::Value::Null;
        let params = event.get("params").unwrap_or(&empty);
        let Some((request_id, title, body, persistent)) = Self::classify(source, method, params)
        else {
            return;
        };
        // Persistent notifications get a stable id derived from the request so
        // that a re-posted approval REPLACES the stale one on every platform
        // (remove_active is a no-op on macOS/Windows, but id reuse is not).
        let notif_id = if persistent {
            Self::stable_notif_id(&request_id)
        } else {
            self.next_id.fetch_add(1, Ordering::Relaxed).max(1)
        };
        let shown = app
            .notification()
            .builder()
            .title(&title)
            .body(&body)
            .id(notif_id)
            .show();
        if shown.is_err() {
            return;
        }
        if persistent {
            let mut map = self.pending.lock().unwrap_or_else(|e| e.into_inner());
            if map.len() >= MAX_TRACKED_IDS {
                // Unbounded growth guard: drop the oldest tracked entries.
                let stale: Vec<String> = map.keys().take(8).cloned().collect();
                for key in stale {
                    if let Some(nid) = map.remove(&key) {
                        let _ = NotificationExt::notification(app).remove_active(vec![nid]);
                    }
                }
            }
            map.insert(request_id, notif_id);
        }
    }

    /// Deterministic positive notification id for a request_id (FNV-1a over
    /// the bytes; keeps ids stable across process restarts within a session).
    fn stable_notif_id(request_id: &str) -> i32 {
        let mut hash: u32 = 2_166_136_261;
        for byte in request_id.bytes() {
            hash ^= u32::from(byte);
            hash = hash.wrapping_mul(16_777_619);
        }
        // Reserve 0 for "unset" and keep the value in the positive i32 range.
        (hash & 0x7fff_ffff).max(1) as i32
    }

    /// Dismiss a tracked approval notification once its request is resolved.
    pub(crate) fn clear(&self, app: &tauri::AppHandle, request_id: &str) {
        let nid = self
            .pending
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .remove(request_id);
        if let Some(nid) = nid {
            let _ = NotificationExt::notification(app).remove_active(vec![nid]);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn classifies_approval_request_as_persistent() {
        let params = json!({ "request_id": "ap_1", "tool_name": "shell_exec", "summary": "rm -rf" });
        let got = SystemBridge::classify("local_agent", "approval/request", &params).unwrap();
        assert_eq!(got.0, "ap_1");
        assert!(got.3, "approval must be persistent");
        assert!(got.1.contains("shell_exec"));
    }

    #[test]
    fn approval_without_request_id_is_ignored() {
        let params = json!({ "tool_name": "shell_exec" });
        assert!(SystemBridge::classify("local_agent", "approval/request", &params).is_none());
    }

    #[test]
    fn classifies_turn_done_by_reason() {
        let done = SystemBridge::classify(
            "local_agent",
            "turn/done",
            &json!({ "finish_reason": "cancelled" }),
        )
        .unwrap();
        assert_eq!(done.2, "Turn cancelled");
        let stop = SystemBridge::classify(
            "local_agent",
            "turn/done",
            &json!({ "finish_reason": "stop" }),
        )
        .unwrap();
        assert_eq!(stop.2, "Turn completed");
        assert!(!stop.3);
    }

    #[test]
    fn classifies_exit_events_per_source() {
        let agent = SystemBridge::classify("local_agent", "agent/exited", &json!({})).unwrap();
        assert!(agent.2.contains("Local coding agent"));
        let host = SystemBridge::classify("workspace_host", "host/exited", &json!({})).unwrap();
        assert!(host.2.contains("Workspace host"));
    }

    #[test]
    fn ignores_uninteresting_methods() {
        assert!(SystemBridge::classify("local_agent", "thread/updated", &json!({})).is_none());
    }

    #[test]
    fn stable_notif_id_is_deterministic_and_positive() {
        let a = SystemBridge::stable_notif_id("ap_123");
        let b = SystemBridge::stable_notif_id("ap_123");
        let c = SystemBridge::stable_notif_id("ap_124");
        assert_eq!(a, b);
        assert!(a > 0);
        assert_ne!(a, c);
    }
}