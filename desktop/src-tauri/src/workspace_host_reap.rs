//! Child-process reaping helpers shared by the workspace host and local agent
//! readers. Split out to keep `workspace_host.rs` under the 500-line budget.

use std::process::Child;
use std::time::{Duration, Instant};

/// Wait up to `timeout` for `child` to exit on its own, then kill and reap it.
/// Returns `true` if the child exited voluntarily within the window.
pub(crate) fn terminate_child(child: &mut Child, timeout: Duration) -> bool {
    let deadline = Instant::now() + timeout;
    let mut exited = false;
    while Instant::now() < deadline {
        match child.try_wait() {
            Ok(Some(_)) => {
                exited = true;
                break;
            }
            Ok(None) => std::thread::sleep(Duration::from_millis(25)),
            Err(_) => break,
        }
    }
    if !exited {
        let _ = child.kill();
        let _ = child.wait();
    }
    exited
}